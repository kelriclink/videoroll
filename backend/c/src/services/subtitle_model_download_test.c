#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_model_download_test.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>

#define DOWNLOAD_BODY_MAX (2U*1024U*1024U)
#define DOWNLOAD_SHAPE_MAX 524288U
#define DOWNLOAD_HOLD "{\"detail\":\"model download execution is not migrated\"}"
#define DOWNLOAD_SYNTAX "Failed to parse the request body as JSON"
#define DOWNLOAD_TYPED "Failed to deserialize the JSON body into the target type"
typedef struct {const char *s;size_t n;} span;
typedef enum {ENGINE,MODEL,NAME,REVISION,FORCE,FIELD_COUNT} field;
static const char *const names[FIELD_COUNT]={"engine","model","name","revision","force"};
static span lit(const char *s){return (span){s,strlen(s)};}
static span str(yyjson_val *v,const char *fallback){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:lit(fallback);
}
static bool same(span s,const char *x){return s.n==strlen(x)&&!memcmp(s.s,x,s.n);}
static bool trim(span *s){
    size_t start=0,n=0;
    if(!vr_management_trim_unicode_space(s->s,s->n,&start,&n))return false;
    s->s+=start;s->n=n;return true;
}
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static int reply(int status,const char *body,char **response){
    *response=strdup(body);return *response?status:500;
}
static int invalid(const char *detail,char **response){
    /* All callers pass static text or qualified ASCII engine token. */
    char body[256];int n=snprintf(body,sizeof(body),"{\"detail\":\"invalid input: %s\"}",detail);
    return n>0&&(size_t)n<sizeof(body)?reply(400,body,response):500;
}
static size_t find_field(yyjson_val *key){
    for(size_t i=0;i<FIELD_COUNT;i++)if(same(str(key,""),names[i]))return i;
    return FIELD_COUNT;
}
static int number_error(yyjson_val *v){
    /* Serde peek_invalid_type parses a wrong numeric type. Unknown
     * numbers remain raw IgnoredAny instead. */
    yyjson_doc *doc=yyjson_read(yyjson_get_raw(v),yyjson_get_len(v),0);
    if(!doc)return 400;
    double x=yyjson_get_num(yyjson_doc_get_root(doc));
    int code=fabs(x)>1e308?501:422;
    yyjson_doc_free(doc);return code;
}
static int type_of(size_t which,yyjson_val *v){
    if(yyjson_is_raw(v))return number_error(v);
    if(which==FORCE)return yyjson_is_bool(v)?0:422;
    if((which==NAME||which==REVISION)&&yyjson_is_null(v))return 0;
    return yyjson_is_str(v)?0:422;
}
static bool alnum_ascii(unsigned char c){
    return (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}
static bool name_valid(span s,bool replace_slash){
    if(!s.n||!alnum_ascii((unsigned char)s.s[0]))return false;
    size_t bytes=0;
    for(size_t i=0;i<s.n;i++){
        unsigned char c=(unsigned char)s.s[i];
        if(c=='/'&&replace_slash)bytes+=2U;
        else{
            if(!alnum_ascii(c)&&c!='.'&&c!='_'&&c!='-')return false;
            ++bytes;
        }
        if(bytes>64U)return false;
    }
    return true;
}
static bool controls(span s){
    for(int32_t at=0;at<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)s.s,at,(int32_t)s.n,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return true;
    }
    return false;
}
/* Revision and repository segments have different syntax: revision
 * permits backslashes; repo does not, and has a separate <=2 ID check. */
static bool path_parts(span s,bool repo,size_t *count){
    *count=0;
    if(!s.n||controls(s)||(repo&&memchr(s.s,'\\',s.n)))return false;
    size_t start=0;
    for(size_t i=0;i<=s.n;i++){
        if(i!=s.n&&s.s[i]!='/')continue;
        span part={s.s+start,i-start};
        if(!part.n||same(part,".")||same(part,".."))return false;
        ++*count;start=i+1U;
    }
    return true;
}
static int preflight(yyjson_val *values[FIELD_COUNT],char **response,bool *qualified){
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))
        return reply(409,"{\"detail\":\"conflict: V1 model download disabled\"}",response);
    span raw_engine=str(values[ENGINE],"cuda-whisper"),engine=raw_engine,model=str(values[MODEL],"");
    if(!trim(&engine)||!trim(&model))return 501;
    /* Known ASCII normalization is source-equivalent; do not echo
     * uncertain/non-ASCII/oversized dynamic engine diagnostics. */
    char normalized[65];
    if(engine.n>=sizeof(normalized))return 501;
    for(size_t i=0;i<engine.n;i++){
        unsigned char c=(unsigned char)engine.s[i];
        if(!alnum_ascii(c)&&c!='.'&&c!='_'&&c!='-')return 501;
        normalized[i]=(char)(c>='A'&&c<='Z'?c+('a'-'A'):c);
    }
    normalized[engine.n]=0;
    bool openvino=!strcmp(normalized,"openvino"),cuda=!strcmp(normalized,"cuda-whisper"),embedding=!strcmp(normalized,"embedding");
    if(!openvino&&!cuda&&!embedding){
        char detail[128];int n=snprintf(detail,sizeof(detail),"unsupported model download engine: %s",normalized);
        return n>0&&(size_t)n<sizeof(detail)?invalid(detail,response):500;
    }
    if(!model.n)return invalid("model is required",response);
    static const struct {const char *engine,*model,*repo,*name;} aliases[]={
        {"openvino","tiny","OpenVINO/whisper-tiny-fp16-ov","whisper-tiny-fp16-ov"},
        {"openvino","base","OpenVINO/whisper-base-fp16-ov","whisper-base-fp16-ov"},
        {"openvino","small","OpenVINO/whisper-small-fp16-ov","whisper-small-fp16-ov"},
        {"openvino","medium","OpenVINO/whisper-medium-fp16-ov","whisper-medium-fp16-ov"},
        {"openvino","large-v3","OpenVINO/whisper-large-v3-fp16-ov","whisper-large-v3-fp16-ov"},
        {"cuda-whisper","large-v3","Systran/faster-whisper-large-v3","large-v3"},
        {"cuda-whisper","large-v3-turbo","h2oai/faster-whisper-large-v3-turbo","large-v3-turbo"},
        {"embedding","bge-small-zh-v1.5","BAAI/bge-small-zh-v1.5","bge-small-zh-v1.5"},
        {"embedding","bge-m3","BAAI/bge-m3","bge-m3"}
    };
    span repo=model,default_name=model;
    bool replace_slash=true;
    for(size_t i=0;i<sizeof(aliases)/sizeof(*aliases);i++){
        if(!strcmp(normalized,aliases[i].engine)&&same(model,aliases[i].model)){
            repo=lit(aliases[i].repo);default_name=lit(aliases[i].name);replace_slash=false;break;
        }
    }
    span name=str(values[NAME],"");
    if(name.n)replace_slash=false;
    else name=default_name;
    if(!trim(&name))return 501;
    /* snapshot_into compares the ORIGINAL raw engine, not the normalized
     * value. The embedding sanitizer maps every scalar to one char or
     * slash/backslash to two, capped at 96: blank/dot/dotdot are the only
     * invalid outputs and cannot arise from another nonblank input. We
     * need not construct the actual filename or resolve any path. */
    if(same(raw_engine,"embedding")){
        if(!name.n)return invalid("model is required",response);
        if(same(name,".")||same(name,".."))return invalid("invalid embedding model name",response);
    }else if(!name_valid(name,replace_slash))return invalid("invalid model name",response);
    span revision=str(values[REVISION],"main");
    if(!revision.n)revision=lit("main");
    size_t count=0;
    if(revision.n>256U||!path_parts(revision,false,&count))return invalid("invalid model revision",response);
    if(repo.n>4096U||!path_parts(repo,true,&count)||count>50U)
        return invalid("invalid Hugging Face repository or file path",response);
    if(count>2U)return invalid("invalid HF model repository ID",response);
    /* First filesystem create_dir_all would occur here in Rust. Hold. */
    if(qualified)*qualified=true;
    return 501;
}
int vr_subtitle_model_download_qualify(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain,bool *qualified){
    if(qualified)*qualified=false;
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
    if(!alive(cancelled))return reply(503,"{\"detail\":\"model download interrupted\"}",response);
    if(length>DOWNLOAD_BODY_MAX)return reply(413,"{\"detail\":\"model download request exceeds bound\"}",response);
    char *copy=NULL;yyjson_doc *doc=NULL;
    if(body&&!memchr(body,0,length)){
        copy=calloc(1U,length+YYJSON_PADDING_SIZE);
        if(!copy)return 500;
        memcpy(copy,body,length);
        doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,NULL);
    }
    int status=400;
    if(!doc)goto done;
    if(yyjson_doc_get_val_count(doc)>DOWNLOAD_SHAPE_MAX){status=501;goto done;}
    yyjson_val *root=yyjson_doc_get_root(doc),*values[FIELD_COUNT]={0},*key,*v;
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
            values[which]=v;
        }
        if(!seen[MODEL]){status=422;goto done;}
    }else if(yyjson_is_arr(root)){
        yyjson_arr_foreach(root,i,n,v){
            if(!alive(cancelled)){status=503;goto done;}
            if(i>=FIELD_COUNT){status=400;goto done;}
            if((status=type_of(i,v)))goto done;
            values[i]=v;
        }
        /* force has explicit default; model/name/revision do not for seq. */
        if(yyjson_arr_size(root)<4U){status=422;goto done;}
    }else{status=yyjson_is_raw(root)?number_error(root):422;goto done;}
    status=preflight(values,response,qualified);
done:
    yyjson_doc_free(doc);
    if(copy)vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);
    free(copy);
    if(!alive(cancelled)){if(qualified)*qualified=false;free(*response);*response=NULL;status=503;}
    if(*response)return status;
    if(status==400||status==422){*plain=true;return reply(status,status==400?DOWNLOAD_SYNTAX:DOWNLOAD_TYPED,response);}
    if(status==503)return reply(503,"{\"detail\":\"model download interrupted\"}",response);
    if(status==501)return reply(501,DOWNLOAD_HOLD,response);
    return 500;
}

int vr_subtitle_model_download_preflight(const char *body,size_t length,
                                        const atomic_bool *cancelled,char **response,bool *plain){
    return vr_subtitle_model_download_qualify(body,length,cancelled,response,plain,NULL);
}
