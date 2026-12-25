#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_test.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unicode/utf8.h>

#define EMBEDDING_BODY_MAX (2U*1024U*1024U)
#define EMBEDDING_SHAPE_MAX 524288U
#define EMBEDDING_HOLD "{\"detail\":\"embedding test provider execution is not migrated\"}"
#define EMBEDDING_SYNTAX "Failed to parse the request body as JSON"
#define EMBEDDING_TYPED "Failed to deserialize the JSON body into the target type"

typedef enum {TEXT,PROVIDER,MODEL,API_KEY,BASE_URL,TIMEOUT,MODEL_DIR,DIMENSIONS,DEVICE,FIELD_COUNT} field;
static const char *const names[FIELD_COUNT]={"text","provider","model","api_key","base_url","timeout_seconds","model_dir","dimensions","device"};
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static int reply(int status,const char *body,char **response){
    *response=strdup(body);return *response?status:500;
}
static size_t find_field(yyjson_val *key){
    const char *s=yyjson_get_str(key);size_t n=yyjson_get_len(key);
    for(size_t i=0;i<FIELD_COUNT;i++)if(n==strlen(names[i])&&!memcmp(s,names[i],n))return i;
    return FIELD_COUNT;
}
/* Deserialize recognized numbers only. Serde IgnoredAny does not convert
 * unknown numbers into f64, and unknown nested Values need not take the
 * regular Value recursion path. Raw tokens preserve exact usize syntax
 * (e.g. -0 and 1.0 are F64, not unsigned integer). */
static int number_type(size_t which,yyjson_val *v){
    if(!yyjson_is_raw(v))return 422;
    const char *raw=yyjson_get_raw(v);size_t n=yyjson_get_len(v);
    if(which==DIMENSIONS){
        size_t result=0;bool integer=n>0;
        for(size_t i=0;i<n;i++){
            unsigned char c=(unsigned char)raw[i];
            if(c<'0'||c>'9'||result>(SIZE_MAX-(size_t)(c-'0'))/10U){integer=false;break;}
            result=result*10U+(size_t)(c-'0');
        }
        if(integer)return 0;
    }
    /* Determine syntactic numeric overflow before typed visitor rejection.
     * Serde peek_invalid_type parses a number even for a wrong string or
     * struct type. Finite near-f64 limit may round differently; hold. */
    yyjson_doc *number=yyjson_read(raw,n,0);
    if(!number)return 400;
    yyjson_val *value=yyjson_doc_get_root(number);
    double x=yyjson_get_num(value);
    int status=fabs(x)>1e308?501:which==TIMEOUT?0:422;
    yyjson_doc_free(number);
    return status;
}
static int type_of(size_t which,yyjson_val *v){
    if(which!=TEXT&&yyjson_is_null(v))return 0;
    if(which==TIMEOUT||which==DIMENSIONS||yyjson_is_raw(v))return number_type(which,v);
    return yyjson_is_str(v)?0:422;
}

void vr_embedding_test_input_clear(vr_embedding_test_input *in){
    if(!in)return;
    free(in->text);free(in->provider);free(in->model);free(in->base_url);free(in->model_dir);free(in->device);
    if(in->api_key){vr_crypto_clear(in->api_key,in->api_key_length+1U);free(in->api_key);}
    memset(in,0,sizeof(*in));
}
static char *copy_bytes(const char *s,size_t n){
    char *p=malloc(n+1U);if(p){memcpy(p,s,n);p[n]=0;}return p;
}
static int collect(vr_embedding_test_input *in,yyjson_val **values,const char *text,size_t text_len){
    in->text=copy_bytes(text,text_len);in->text_length=text_len;
    if(!in->text)return 500;
    char **dest[FIELD_COUNT]={NULL,&in->provider,&in->model,&in->api_key,&in->base_url,
        NULL,&in->model_dir,NULL,&in->device};
    for(size_t k=PROVIDER;k<FIELD_COUNT;k++){
        yyjson_val *v=values[k];
        if(!v||yyjson_is_null(v))continue;
        if(k==DIMENSIONS){
            const char *raw=yyjson_get_raw(v);size_t n=yyjson_get_len(v),x=0;
            for(size_t j=0;j<n;j++)x=x*10U+(size_t)(raw[j]-'0');
            in->dimensions=x;in->has_dimensions=true;
        }else if(k==TIMEOUT){
            yyjson_doc *number=yyjson_read(yyjson_get_raw(v),yyjson_get_len(v),0);
            if(!number)return 500;
            in->timeout_seconds=yyjson_get_num(yyjson_doc_get_root(number));in->has_timeout=true;
            yyjson_doc_free(number);
        }else {
            const char *str=yyjson_get_str(v);size_t n=yyjson_get_len(v);
            if(!str||memchr(str,0,n))return 501; /* explicit conservative C-string hold */
            *dest[k]=copy_bytes(str,n);if(!*dest[k])return 500;
            if(k==API_KEY)in->api_key_length=n;
        }
    }
    return 200;
}
static int parse(const char *body,size_t length,const atomic_bool *cancelled,
                 vr_embedding_test_input *input,char **response,bool *plain){
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
    if(!alive(cancelled))return reply(503,"{\"detail\":\"embedding test interrupted\"}",response);
    if(length>EMBEDDING_BODY_MAX)return reply(413,"{\"detail\":\"embedding test request exceeds bound\"}",response);
    /* Scrub padded mutable parser copy: known optional api_key is only
     * checked for JSON type; no string copy/lookup/decode is performed. */
    char *copy=NULL;yyjson_doc *doc=NULL;
    if(body&&!memchr(body,0,length)){
        copy=calloc(1U,length+YYJSON_PADDING_SIZE);
        if(!copy)return 500;
        memcpy(copy,body,length);
        doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,NULL);
    }
    int status=400;const char *text="hello world";size_t text_len=strlen(text);
    if(!doc)goto done;
    if(yyjson_doc_get_val_count(doc)>EMBEDDING_SHAPE_MAX){status=501;goto done;}
    yyjson_val *root=yyjson_doc_get_root(doc),*key,*v;
    yyjson_val *values[FIELD_COUNT]={0};
    size_t i,n;
    if(yyjson_is_obj(root)){
        bool seen[FIELD_COUNT]={0};
        yyjson_obj_foreach(root,i,n,key,v){
            if(!alive(cancelled)){status=503;goto done;}
            size_t which=find_field(key);
            if(which==FIELD_COUNT)continue;
            if(seen[which]){status=422;goto done;}
            seen[which]=true;
            if((status=type_of(which,v)))goto done;
            if(input)values[which]=v;
            if(which==TEXT){text=yyjson_get_str(v);text_len=yyjson_get_len(v);}
        }
    }else if(yyjson_is_arr(root)){
        /* The text field has an explicit serde default, but the eight
         * remaining fields do not have one for positional sequences. */
        yyjson_arr_foreach(root,i,n,v){
            if(!alive(cancelled)){status=503;goto done;}
            if(i>=FIELD_COUNT){status=400;goto done;}
            if((status=type_of(i,v)))goto done;
            if(input)values[i]=v;
            if(i==TEXT){text=yyjson_get_str(v);text_len=yyjson_get_len(v);}
        }
        if(yyjson_arr_size(root)<FIELD_COUNT){status=422;goto done;}
    }else{status=yyjson_is_raw(root)?number_type(FIELD_COUNT,root):422;goto done;}
    size_t start=0,ntrim=0;
    if(!vr_management_trim_unicode_space(text,text_len,&start,&ntrim)){status=501;goto done;}
    if(!ntrim){status=reply(400,"{\"detail\":\"invalid input: text is required\"}",response);goto done;}
    size_t count=0;
    for(int32_t at=0;at<(int32_t)ntrim;){
        UChar32 cp;U8_NEXT((const uint8_t*)text+start,at,(int32_t)ntrim,cp);
        if(cp<0){status=501;goto done;}
        if(++count>2000U){status=reply(400,"{\"detail\":\"invalid input: text too long (max 2000 chars)\"}",response);goto done;}
    }
    /* Rust loads settings (including credential/endpoint) BEFORE all
     * further semantic overrides. Do not fake these later diagnostics. */
    status=input?collect(input,values,text+start,ntrim):501;
done:
    yyjson_doc_free(doc);
    if(copy)vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);
    free(copy);
    if(!alive(cancelled)){free(*response);*response=NULL;status=503;}
    if(status!=200&&input)vr_embedding_test_input_clear(input);
    if(status==200||*response)return status;
    if(status==400||status==422){*plain=true;return reply(status,status==400?EMBEDDING_SYNTAX:EMBEDDING_TYPED,response);}
    if(status==503)return reply(503,"{\"detail\":\"embedding test interrupted\"}",response);
    if(status==501)return reply(501,EMBEDDING_HOLD,response);
    return 500;
}

int vr_subtitle_embedding_test_preflight(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain){
    return parse(body,length,cancelled,NULL,response,plain);
}
int vr_embedding_test_parse(const char *body,size_t length,const atomic_bool *cancelled,
                            vr_embedding_test_input *input,char **response,bool *plain){
    if(!input)return 500;
    memset(input,0,sizeof(*input));
    return parse(body,length,cancelled,input,response,plain);
}
