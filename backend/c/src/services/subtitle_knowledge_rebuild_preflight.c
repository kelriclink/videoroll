#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define LIMIT (2U*1024U*1024U)
#define DATA_ERROR "Failed to deserialize the JSON body into the target type"
#define SYNTAX_ERROR "Failed to parse the request body as JSON"
#define HOLD "{\"detail\":\"knowledge embedding rebuild is not migrated yet\"}"
#define INTERNAL "{\"detail\":\"internal server error\"}"
#define CANCELLED "{\"detail\":\"knowledge embedding rebuild validation interrupted\"}"

static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool space(char c){return c==' '||c=='\t'||c=='\r'||c=='\n';}
static size_t ws(const char *s,size_t n,size_t p){while(p<n&&space(s[p]))++p;return p;}
static int reply(char **out,bool *plain,int status,const char *message){
    *plain=status==400||status==422;*out=strdup(message);
    return *out?status:500;
}
static int business(char **out,bool *plain,int status,const char *message){
    *plain=false;*out=strdup(message);return *out?status:500;
}
static int location(char **out,bool *plain,int status,const char *detail,const char *body,size_t offset){
    size_t line=1U,column=0U;
    for(size_t i=0;i<offset;++i){if(body[i]=='\n'){++line;column=0U;}else ++column;}
    char result[256];
    int n=snprintf(result,sizeof(result),"%s: %s at line %zu column %zu",
        status==400?SYNTAX_ERROR:DATA_ERROR,detail,line,column);
    return n>0&&(size_t)n<sizeof(result)?reply(out,plain,status,result):500;
}
static bool same_string(yyjson_val *v,const char *s){
    size_t n=strlen(s);
    return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
/* Only after syntactic proof, for three recognized valid sequence slots.
 * No value echo; scan quoted string delimiters/escapes or raw scalar. */
static size_t skip_slot(const char *s,size_t n,size_t p){
    p=ws(s,n,p);
    if(p<n&&s[p]=='"'){
        ++p;while(p<n){char c=s[p++];if(c=='\\'&&p<n){++p;continue;}if(c=='"')break;}
    }else while(p<n&&!space(s[p])&&s[p]!=','&&s[p]!=']')++p;
    return ws(s,n,p);
}
/* Decode a recognized raw number only. Serde i64 rejects decimal/exponent
 * even integral values and lexical -0 (serde represents it as f64).
 * Avoid a false type error near the f64 boundary. Unknown fields never
 * reach this helper. */
static int numeric(yyjson_val *v,bool want_i64,int64_t *out){
    if(!yyjson_is_raw(v))return 422;
    const char *raw=yyjson_get_raw(v);size_t n=yyjson_get_len(v);
    yyjson_doc *num=yyjson_read(raw,n,0U);
    if(!num)return 400;
    yyjson_val *value=yyjson_doc_get_root(num);
    int status=422;
    if(fabs(yyjson_get_num(value))>1e308)status=501;
    else if(want_i64){
        if(n==2U&&!memcmp(raw,"-0",2U))status=422;
        else if(yyjson_is_sint(value)){*out=yyjson_get_sint(value);status=200;}
        else if(yyjson_is_uint(value)&&yyjson_get_uint(value)<=INT64_MAX){
            *out=(int64_t)yyjson_get_uint(value);status=200;
        }
    }
    yyjson_doc_free(num);return status;
}
static int typed_error(char **out,bool *plain,int status){
    if(status==501)return business(out,plain,501,HOLD);
    return reply(out,plain,status,status==400?SYNTAX_ERROR:DATA_ERROR);
}
static int field_check(yyjson_val *v,size_t index,int64_t *limit){
    if(index==2U)return numeric(v,true,limit);
    if(yyjson_is_null(v)||yyjson_is_str(v))return 200;
    return yyjson_is_raw(v)?numeric(v,false,limit):422;
}
void vr_knowledge_rebuild_input_clear(vr_knowledge_rebuild_input *in){
    if(in){free(in->item_type);free(in->status);memset(in,0,sizeof(*in));}
}
static int rebuild_parse(const char *body,size_t length,
    bool writes_enabled,const atomic_bool *cancelled,vr_knowledge_rebuild_input *in,char **response,bool *plain){
    if(in&&(in->item_type||in->status||in->limit))return 500;
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
    if(!active(cancelled))return business(response,plain,503,CANCELLED);
    if(!body&&length==0U)body="";
    if(!body||length>LIMIT)return business(response,plain,501,HOLD);
    size_t first=ws(body,length,0U);
    if(first==length)return location(response,plain,400,"EOF while parsing a value",body,length);
    size_t last=length;while(last>first&&space(body[last-1U]))--last;
    char *copy=malloc(length+YYJSON_PADDING_SIZE);
    if(!copy)return business(response,plain,500,INTERNAL);
    memcpy(copy,body,length);memset(copy+length,0,YYJSON_PADDING_SIZE);
    yyjson_read_err error={0};
    yyjson_doc *doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,&error);
    int status;
    if(!doc){
        status=error.code==YYJSON_READ_ERROR_INVALID_STRING
          ?business(response,plain,501,HOLD)
          :error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION
            ?business(response,plain,500,INTERNAL):reply(response,plain,400,SYNTAX_ERROR);
        goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(doc),*item_type=NULL,*status_filter=NULL;
    int64_t limit=1000;
    if(yyjson_is_obj(root)){
        bool seen[3]={false,false,false};
        static const char *const names[]={"item_type","status","limit"};
        size_t i,n;yyjson_val *key,*value;
        yyjson_obj_foreach(root,i,n,key,value){
            if(!active(cancelled)){status=business(response,plain,503,CANCELLED);goto done;}
            size_t field=3U;
            for(size_t j=0;j<3U;++j)if(same_string(key,names[j])){field=j;break;}
            if(field==3U)continue; /* IgnoredAny */
            if(seen[field]){status=typed_error(response,plain,422);goto done;}
            seen[field]=true;
            int typed=field_check(value,field,&limit);
            if(typed!=200){status=typed_error(response,plain,typed);goto done;}
            if(field==0U)item_type=value;
            if(field==1U)status_filter=value;
        }
    }else if(yyjson_is_arr(root)){
        size_t n=yyjson_arr_size(root);
        /* Each field has a serde default, including absent sequence slots. */
        for(size_t i=0;i<n&&i<3U;++i){
            yyjson_val *v=yyjson_arr_get(root,i);
            int typed=field_check(v,i,&limit);
            if(typed!=200){status=typed_error(response,plain,typed);goto done;}
            if(i==0U)item_type=v;
            if(i==1U)status_filter=v;
        }
        if(n>3U){
            size_t p=first+1U;
            for(size_t i=0;i<3U;++i){p=skip_slot(body,length,p);if(p<length&&body[p]==',')++p;}
            p=ws(body,length,p);
            status=location(response,plain,400,"trailing characters",body,p<length?p+1U:p);goto done;
        }
    }else{
        if(yyjson_is_null(root))status=location(response,plain,422,"invalid type: null, expected struct RebuildRequest",body,last);
        else if(yyjson_is_bool(root))status=location(response,plain,422,
            yyjson_get_bool(root)?"invalid type: boolean `true`, expected struct RebuildRequest":
                "invalid type: boolean `false`, expected struct RebuildRequest",body,last);
        else status=typed_error(response,plain,yyjson_is_raw(root)?numeric(root,false,&limit):422);
        goto done;
    }
    /* Original handler order after successful typed extraction. The
     * status filter is not validated until the later DB query; no access. */
    if(!writes_enabled)status=business(response,plain,409,"{\"detail\":\"conflict: V1 knowledge embedding rebuild disabled\"}");
    else if(item_type&&!yyjson_is_null(item_type)&&!same_string(item_type,"term")&&!same_string(item_type,"document"))
        status=business(response,plain,400,"{\"detail\":\"invalid input: item_type must be term or document\"}");
    else if(limit<1||limit>10000)
        status=business(response,plain,400,"{\"detail\":\"invalid input: limit must be between 1 and 10000\"}");
    else if(!in)status=business(response,plain,501,HOLD);
    else{
        status=200;
        if(yyjson_is_str(status_filter)&&yyjson_get_len(status_filter)){
            size_t n=yyjson_get_len(status_filter);const char *s=yyjson_get_str(status_filter);
            if(n>65536U||memchr(s,0,n))status=business(response,plain,501,HOLD);
            else if(!(in->status=strndup(s,n)))status=business(response,plain,500,INTERNAL);
        }
        if(status==200&&yyjson_is_str(item_type)&&!(in->item_type=strdup(yyjson_get_str(item_type))))
            status=business(response,plain,500,INTERNAL);
        if(status==200)in->limit=limit;
    }
done:
    yyjson_doc_free(doc);vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);
    if(!active(cancelled)){
        free(*response);*response=NULL;status=business(response,plain,503,CANCELLED);
    }
    if(status!=200)vr_knowledge_rebuild_input_clear(in);
    return status;
}
int vr_subtitle_knowledge_rebuild_preflight(const char *body,size_t length,
    bool writes_enabled,const atomic_bool *cancelled,char **response,bool *plain){
    return rebuild_parse(body,length,writes_enabled,cancelled,NULL,response,plain);
}
int vr_knowledge_rebuild_parse(const char *body,size_t length,bool writes_enabled,
    const atomic_bool *cancelled,vr_knowledge_rebuild_input *in,char **response,bool *plain){
    if(!in)return 500;
    return rebuild_parse(body,length,writes_enabled,cancelled,in,response,plain);
}
