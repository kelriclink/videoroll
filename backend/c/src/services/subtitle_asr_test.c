#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_asr_test.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <unicode/utf8.h>

#define ASR_BODY_MAX (2U*1024U*1024U)
#define ASR_SHAPE_MAX 524288U
#define ASR_HOLD "{\"detail\":\"ASR test provider execution is not migrated\"}"
typedef struct {const char *s;size_t n;} span;
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool equals(span value,const char *literal){
    size_t n=strlen(literal);return value.n==n&&!memcmp(value.s,literal,n);
}
static yyjson_val *field(yyjson_val *root,const char *name){
    yyjson_val *key,*v,*result=NULL;size_t i,n;
    if(yyjson_is_obj(root)){
        yyjson_obj_foreach(root,i,n,key,v)
            if(equals((span){yyjson_get_str(key),yyjson_get_len(key)},name))result=v;
    }
    return result;
}
/* Serde Value deserializes ignored keys too. Preserve its depth boundary;
 * very large finite doubles are deliberately held, not called invalid. */
static bool walk(yyjson_val *v,unsigned depth,const atomic_bool *cancelled,bool *uncertain){
    if(!alive(cancelled))return false;
    if(yyjson_is_num(v)){double x=yyjson_get_num(v);if(fabs(x)>1e308)*uncertain=true;}
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *item,*key;size_t i,n;
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,item)if(!walk(item,depth+1U,cancelled,uncertain))return false;}
    else{yyjson_obj_foreach(v,i,n,key,item)if(!walk(item,depth+1U,cancelled,uncertain))return false;}
    return true;
}
static size_t scalars(yyjson_val *v){
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),count=0;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return SIZE_MAX;++count;}
    return count;
}
static span trimmed(yyjson_val *root,const char *key,const char *fallback){
    yyjson_val *v=field(root,key);
    span s=yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){fallback,strlen(fallback)};
    size_t start=0,length=0;
    if(vr_management_trim_unicode_space(s.s,s.n,&start,&length)){s.s+=start;s.n=length;}
    return s;
}
static int literal_response(int code,const char *s,char **response){
    *response=strdup(s);return *response?code:500;
}
static int invalid(const char *key,const char *message,char **response){
    char out[256];int n=snprintf(out,sizeof(out),"{\"detail\":\"invalid input: %s %s\"}",key,message);
    return n>0&&(size_t)n<sizeof(out)?literal_response(400,out,response):500;
}
static int string_check(yyjson_val *root,const char *key,size_t max,bool required,char **response){
    yyjson_val *v=field(root,key);
    if(!v)return required?invalid(key,"is required",response):0;
    if(!yyjson_is_str(v))return invalid(key,"must be a string",response);
    if((required&&!yyjson_get_len(v))||scalars(v)>max)return invalid(key,"length is out of range",response);
    return 0;
}
static int numeric_check(yyjson_val *root,const char *key,double min,double max,char **response){
    yyjson_val *v=field(root,key);
    if(!v||yyjson_is_null(v))return 0;
    if(!yyjson_is_num(v))return invalid(key,"must be numeric",response);
    double x=yyjson_get_num(v);
    if(x<min||x>max){
        /* Reject known outside-range numbers; near-bound float conversion
         * cannot be claimed exact across serde and yyjson. */
        if(fabs(x-min)<=1e-12*(fabs(min)+1.)||fabs(x-max)<=1e-12*(fabs(max)+1.))
            return literal_response(501,ASR_HOLD,response);
        return invalid(key,"out of range",response);
    }
    /* Accepted boundary exactly can hide slightly out-of-range original
     * decimal rounding; avoid later error precedence claims there. */
    if(!yyjson_is_int(v)&&(fabs(x-min)<=1e-12*(fabs(min)+1.)||fabs(x-max)<=1e-12*(fabs(max)+1.)))
        return -1;
    return 0;
}
static int bool_check(yyjson_val *root,const char *key,char **response){
    yyjson_val *v=field(root,key);
    return v&&!yyjson_is_null(v)&&!yyjson_is_bool(v)?invalid(key,"must be boolean",response):0;
}
static bool ascii_alnum(unsigned char c){return (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z');}
static bool valid_account(span s){
    for(size_t i=0;i<s.n;i++){unsigned char c=(unsigned char)s.s[i];if(!ascii_alnum(c)&&c!='_'&&c!='-')return false;}
    return true;
}
static bool valid_cf_model(span s){
    if(s.n<4U||memcmp(s.s,"@cf/",4U))return false;
    for(size_t i=0;i<s.n;i++){unsigned char c=(unsigned char)s.s[i];if(!ascii_alnum(c)&&c!='@'&&c!='/'&&c!='_'&&c!='.'&&c!='-')return false;}
    return true;
}
static int failure(const char *error,const struct timespec *start,char **response){
    struct timespec end;
    if(clock_gettime(CLOCK_MONOTONIC,&end))return 500;
    long long ns=((long long)end.tv_sec-(long long)start->tv_sec)*1000000000LL+end.tv_nsec-start->tv_nsec;
    long long elapsed=ns>0?ns/1000000LL:0LL;
    char out[512];
    int n=snprintf(out,sizeof(out),"{\"ok\":false,\"status_code\":null,\"elapsed_ms\":%lld,\"text\":\"\",\"segments\":0,\"error\":\"invalid input: %s\"}",elapsed,error);
    return n>0&&(size_t)n<sizeof(out)?literal_response(200,out,response):500;
}
int vr_subtitle_asr_test_qualify(vr_asr_test_kind kind,const char *body,size_t length,
                                  const atomic_bool *cancelled,char **response,bool *plain,bool *qualified){
    if(qualified)*qualified=false;
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
    if(!alive(cancelled))return literal_response(503,"{\"detail\":\"ASR test interrupted\"}",response);
    if(length>ASR_BODY_MAX)return literal_response(413,"{\"detail\":\"ASR test request exceeds bound\"}",response);
    /* In-situ decode of an owned padded copy; clear it after freeing
     * the parser. The supplied api_key is inspected only for type/length. */
    char *copy=NULL;yyjson_doc *doc=NULL;
    if(body&&!memchr(body,'\0',length)){
        copy=calloc(1U,length+YYJSON_PADDING_SIZE);
        if(!copy)return 500;
        memcpy(copy,body,length);
        doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU,NULL,NULL);
    }
    bool uncertain=false;int status=501;
    if(!doc||!walk(yyjson_doc_get_root(doc),0U,cancelled,&uncertain)){
        *plain=true;status=literal_response(400,"Failed to parse the request body as JSON",response);goto done;
    }
    if(uncertain||yyjson_doc_get_val_count(doc)>ASR_SHAPE_MAX)goto held;
    yyjson_val *root=yyjson_doc_get_root(doc);
    struct timespec started;
    switch(kind){
    case VR_ASR_TEST_EXTERNAL: {
        if((status=string_check(root,"base_url",2048U,true,response))||
           (status=string_check(root,"api_key",4096U,false,response))||
           (status=string_check(root,"model",256U,false,response)))goto done;
        static const struct {const char *name;double low,high;} checks[]={
            {"batch_size",1.,32.},{"vad_threshold",.1,.95},{"min_silence_ms",50.,5000.},
            {"speech_pad_ms",0.,2000.},{"max_segment_seconds",1.,30.},{"max_segment_chars",10.,500.}
        };
        for(size_t i=0;i<sizeof(checks)/sizeof(*checks);i++){
            status=numeric_check(root,checks[i].name,checks[i].low,checks[i].high,response);
            if(status>0)goto done;
            if(status<0)goto held;
        }
        if((status=bool_check(root,"vad_enabled",response))||
           (status=bool_check(root,"condition_on_previous_text",response)))goto done;
        if(qualified)*qualified=true;
        goto held;
    }
    case VR_ASR_TEST_GROQ: {
        if((status=string_check(root,"api_key",4096U,false,response))||
           (status=string_check(root,"model",256U,false,response)))goto done;
        if(clock_gettime(CLOCK_MONOTONIC,&started)){status=500;goto done;}
        span model=trimmed(root,"model","whisper-large-v3-turbo");
        if(!equals(model,"whisper-large-v3")&&!equals(model,"whisper-large-v3-turbo")){
            status=failure("Groq Whisper model must be whisper-large-v3 or whisper-large-v3-turbo",&started,response);goto done;
        }
        if(qualified)*qualified=true;
        goto held;
    }
    case VR_ASR_TEST_CLOUDFLARE: {
        if((status=string_check(root,"account_id",128U,true,response))||
           (status=string_check(root,"model",256U,true,response))||
           (status=string_check(root,"api_key",4096U,false,response)))goto done;
        if(clock_gettime(CLOCK_MONOTONIC,&started)){status=500;goto done;}
        if(!valid_account(trimmed(root,"account_id",""))){
            status=failure("Cloudflare Workers AI account ID contains invalid characters",&started,response);goto done;
        }
        if(!valid_cf_model(trimmed(root,"model",""))){
            status=failure("Cloudflare Workers AI model must be a valid @cf/ model ID",&started,response);goto done;
        }
        if(qualified)*qualified=true;
        goto held;
    }
    }
held:
    status=literal_response(501,ASR_HOLD,response);
done:
    yyjson_doc_free(doc);
    if(copy)vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);
    free(copy);
    if(!alive(cancelled)){free(*response);*response=NULL;*plain=false;if(qualified)*qualified=false;status=literal_response(503,"{\"detail\":\"ASR test interrupted\"}",response);}
    return status;
}

int vr_subtitle_asr_test_preflight(vr_asr_test_kind kind,const char *body,size_t length,
                                  const atomic_bool *cancelled,char **response,bool *plain){
    return vr_subtitle_asr_test_qualify(kind,body,length,cancelled,response,plain,NULL);
}
