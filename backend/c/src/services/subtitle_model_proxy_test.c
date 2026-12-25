#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT (2U*1024U*1024U)
#define DATA_ERROR "Failed to deserialize the JSON body into the target type"
#define SYNTAX_ERROR "Failed to parse the request body as JSON"
#define HOLD "{\"detail\":\"model proxy test transport is not migrated yet\"}"
#define INTERNAL "{\"detail\":\"internal server error\"}"
#define CANCELLED "{\"detail\":\"model proxy test validation interrupted\"}"

static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool space(char c){return c==' '||c=='\t'||c=='\r'||c=='\n';}
static size_t skip_space(const char *s,size_t n,size_t p){
    while(p<n&&space(s[p]))++p;
    return p;
}
static int reply(char **out,bool *plain,int status,const char *message){
    *plain=status==400||status==422;
    *out=strdup(message);
    return *out?status:500;
}
static int location(char **out,bool *plain,int status,const char *detail,
                    const char *body,size_t offset){
    size_t line=1U,column=0U;
    for(size_t i=0;i<offset;++i){
        if(body[i]=='\n'){++line;column=0U;}else ++column;
    }
    char result[256];
    int n=snprintf(result,sizeof(result),"%s: %s at line %zu column %zu",
        status==400?SYNTAX_ERROR:DATA_ERROR,detail,line,column);
    return n>0&&(size_t)n<sizeof(result)?reply(out,plain,status,result):500;
}
/* Only used for already validated JSON and known string/null sequence
 * slots. Scan syntax without decoding or returning their contents. */
static size_t skip_optional(const char *raw,size_t n,size_t p){
    p=skip_space(raw,n,p);
    if(p<n&&raw[p]=='"'){
        ++p;
        while(p<n){
            char c=raw[p++];
            if(c=='\\'&&p<n){++p;continue;}
            if(c=='"')break;
        }
    }else if(p<=n&&n-p>=4U)p+=4U; /* null */
    return skip_space(raw,n,p);
}
static bool optional_string(yyjson_val *v){return yyjson_is_null(v)||yyjson_is_str(v);}
static int wrong_type(yyjson_val *value,char **response,bool *plain){
    /* A recognized numeric overflow is a serde syntax error, not a
     * string data error. Only parse that numeric token; no URL value. */
    if(yyjson_is_raw(value)){
        yyjson_doc *num=yyjson_read(yyjson_get_raw(value),yyjson_get_len(value),0U);
        if(!num)return reply(response,plain,400,SYNTAX_ERROR);
        /* Near the f64 limit, serde's conversion may overflow even
         * when yyjson returns a finite number. Do not assert a typed
         * 422 there. This branch never examines ignored numbers. */
        const bool uncertain=fabs(yyjson_get_num(yyjson_doc_get_root(num)))>1e308;
        yyjson_doc_free(num);
        if(uncertain)return reply(response,plain,501,HOLD);
    }
    return reply(response,plain,422,DATA_ERROR);
}
int vr_subtitle_model_proxy_test_qualify(const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain,bool *qualified){
    if(qualified)*qualified=false;
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
    if(!active(cancelled))return reply(response,plain,503,CANCELLED);
    if(!body&&length==0U)body="";
    if(!body||length>LIMIT)return reply(response,plain,501,HOLD);
    const size_t first=skip_space(body,length,0U);
    if(first==length)return location(response,plain,400,"EOF while parsing a value",body,length);
    size_t last=length;
    while(last>first&&space(body[last-1U]))--last;
    /* In-situ parse on padded owned memory: only decoded key names and
     * Value types are examined. Secure-clear the copy on every exit.
     * Raw numeric literals let IgnoredAny skip huge unknown numbers. */
    char *copy=malloc(length+YYJSON_PADDING_SIZE);
    if(!copy)return reply(response,plain,500,INTERNAL);
    memcpy(copy,body,length);memset(copy+length,0,YYJSON_PADDING_SIZE);
    yyjson_read_err error={0};
    yyjson_doc *doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,&error);
    int status;
    if(!doc){
        /* Unknown ignored strings may differ from serde validation.
         * Do not claim an exact invalid type or syntax result for those. */
        status=error.code==YYJSON_READ_ERROR_INVALID_STRING
            ?reply(response,plain,501,HOLD)
            :error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION
                ?reply(response,plain,500,INTERNAL):reply(response,plain,400,SYNTAX_ERROR);
        goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(doc);
    if(yyjson_is_obj(root)){
        bool proxy=false,url=false;size_t i,n;yyjson_val *key,*value;
        yyjson_obj_foreach(root,i,n,key,value){
            if(!active(cancelled)){status=reply(response,plain,503,CANCELLED);goto done;}
            bool *seen=NULL;
            if(yyjson_get_len(key)==5U&&!memcmp(yyjson_get_str(key),"proxy",5U))seen=&proxy;
            else if(yyjson_get_len(key)==3U&&!memcmp(yyjson_get_str(key),"url",3U))seen=&url;
            if(!seen)continue;
            if(*seen){status=reply(response,plain,422,DATA_ERROR);goto done;}
            *seen=true;
            if(!optional_string(value)){status=wrong_type(value,response,plain);goto done;}
        }
        if(qualified)*qualified=true;
        status=reply(response,plain,501,HOLD);goto done;
    }
    if(yyjson_is_arr(root)){
        size_t n=yyjson_arr_size(root);
        /* Typed sequence visitor takes two fields, despite Option values. */
        for(size_t i=0;i<n&&i<2U;++i){
            yyjson_val *v=yyjson_arr_get(root,i);
            if(!optional_string(v)){status=wrong_type(v,response,plain);goto done;}
        }
        if(n<2U){
            status=location(response,plain,422,n==0U
                ?"invalid length 0, expected struct Request with 2 elements"
                :"invalid length 1, expected struct Request with 2 elements",body,last);goto done;
        }
        if(n>2U){
            size_t p=skip_optional(body,length,first+1U);
            if(p<length&&body[p]==',')p=skip_optional(body,length,p+1U);
            if(p<length&&body[p]==',')p=skip_space(body,length,p+1U);
            status=location(response,plain,400,"trailing characters",body,p<length?p+1U:p);goto done;
        }
        if(qualified)*qualified=true;
        status=reply(response,plain,501,HOLD);goto done;
    }
    if(yyjson_is_null(root))status=location(response,plain,422,"invalid type: null, expected struct Request",body,last);
    else if(yyjson_is_bool(root))status=location(response,plain,422,
        yyjson_get_bool(root)?"invalid type: boolean `true`, expected struct Request":
            "invalid type: boolean `false`, expected struct Request",body,last);
    else status=wrong_type(root,response,plain); /* Never echo string value. */
done:
    yyjson_doc_free(doc);vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);
    if(!active(cancelled)){
        if(qualified)*qualified=false;
        free(*response);*response=NULL;status=reply(response,plain,503,CANCELLED);
    }
    return status;
}

int vr_subtitle_model_proxy_test_preflight(const char *body,size_t length,
    const atomic_bool *cancelled,char **response,bool *plain){
    return vr_subtitle_model_proxy_test_qualify(body,length,cancelled,response,plain,NULL);
}
