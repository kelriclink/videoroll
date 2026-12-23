#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_read.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define RESPONSE_LIMIT (2U*1024U*1024U)
typedef struct {char *data;size_t size;} capture;
static size_t collect(char *input,size_t size,size_t count,void *context){
    capture *out=context;
    if(size && count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    if(n>RESPONSE_LIMIT-out->size)return 0;
    char *p=realloc(out->data,out->size+n+1U);
    if(!p)return 0;
    out->data=p;memcpy(p+out->size,input,n);out->size+=n;p[out->size]=0;return n;
}
/* Fixed official hosts. Test override admits a bare loopback HTTP origin only,
 * with an explicit environment opt-in; no upload base, userinfo or redirects. */
static CURLU *endpoint(bool categories,vr_error *e){
    CURLU *url=curl_url();
    char *scheme=NULL,*host=NULL,*path=NULL;
    if(!url){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return NULL;}
    const char *allow=getenv("VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK");
    const char *base=getenv("VIDEOROLL_V2_TEST_BILIBILI_BASE");
    if(allow&&!strcmp(allow,"true")&&base){
        if(strchr(base,'?')||strchr(base,'#')||strchr(base,'@')||
           curl_url_set(url,CURLUPART_URL,base,CURLU_DISALLOW_USER)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_SCHEME,&scheme,0U)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_HOST,&host,0U)!=CURLUE_OK||
           curl_url_get(url,CURLUPART_PATH,&path,0U)!=CURLUE_OK||
           strcmp(scheme,"http")||
           (strcmp(host,"127.0.0.1")&&strcasecmp(host,"localhost")&&strcmp(host,"[::1]"))||
           strcmp(path,"/"))goto invalid;
    }else if(curl_url_set(url,CURLUPART_URL,categories?"https://member.bilibili.com/":"https://api.bilibili.com/",CURLU_DISALLOW_USER)!=CURLUE_OK) goto invalid;
    if(curl_url_set(url,CURLUPART_PATH,categories?"/x/vupre/web/archive/pre":"/x/member/web/account",0U)!=CURLUE_OK)goto invalid;
    if(categories){
        struct timespec now;
        if(clock_gettime(CLOCK_REALTIME,&now)!=0)goto invalid;
        char query[64];
        int len=snprintf(query,sizeof(query),"ts=%" PRId64,(int64_t)now.tv_sec*1000+now.tv_nsec/1000000);
        if(len<0||(size_t)len>=sizeof(query)||curl_url_set(url,CURLUPART_QUERY,query,0U)!=CURLUE_OK)goto invalid;
    }
    curl_free(scheme);curl_free(host);curl_free(path);return url;
invalid:
    curl_free(scheme);curl_free(host);curl_free(path);curl_url_cleanup(url);
    vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili test origin must be loopback HTTP");return NULL;
}
typedef struct {
    const atomic_bool *cancelled,*stopping;
    int64_t deadline_ms;
} control;

static int64_t monotonic_ms(void){
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return -1;
    return (int64_t)now.tv_sec*1000+now.tv_nsec/1000000;
}
static bool stopped(const control *c){
    int64_t now=monotonic_ms();
    return now<0||now>=c->deadline_ms||atomic_load(c->cancelled)||atomic_load(c->stopping);
}
static int progress(void *opaque,curl_off_t dltotal,curl_off_t dlnow,curl_off_t ultotal,curl_off_t ulnow){
    (void)dltotal;(void)dlnow;(void)ultotal;(void)ulnow;
    return stopped(opaque)?1:0;
}
static bool fetch(CURLU *url,const char *cookie,capture *out,control *c,vr_error *e){
    CURL *easy=curl_easy_init();
    bool ok=false;long code=0;
    if(!easy||stopped(c))goto done;
    int64_t remaining=c->deadline_ms-monotonic_ms();
    if(remaining<=0)goto done;
    long timeout=remaining>15000?15000L:(long)remaining;
    if(curl_easy_setopt(easy,CURLOPT_CURLU,url)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROTOCOLS_STR,"https,http")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_PROXY,"")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_TIMEOUT_MS,timeout)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOPROGRESS,0L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFOFUNCTION,progress)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_XFERINFODATA,c)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_NOSIGNAL,1L)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_USERAGENT,"videoroll/0.1")!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_COOKIE,cookie)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)RESPONSE_LIMIT)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEFUNCTION,collect)!=CURLE_OK||
       curl_easy_setopt(easy,CURLOPT_WRITEDATA,out)!=CURLE_OK)goto done;
    if(curl_easy_perform(easy)!=CURLE_OK||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<200||code>=300)goto done;
    ok=true;
done:
    if(easy)curl_easy_cleanup(easy);
    if(!ok)vr_error_set(e,VR_ERROR_UNAVAILABLE,"Bilibili metadata service rejected the request");
    return ok;
}
static bool i64(yyjson_val *v,int64_t *value){
    if(yyjson_is_sint(v)){*value=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX){*value=(int64_t)yyjson_get_uint(v);return true;}
    return false;
}
/* Upstream JSON is canonicalized to Rust serde_json's last-duplicate semantics
 * before validating/exposing data. Recursively retain extra category fields. */
static yyjson_mut_val *node(yyjson_mut_doc *out,yyjson_val *v,unsigned depth){
    int64_t id;
    if(depth>8U||!yyjson_is_obj(v)||!i64(yyjson_obj_get(v,"id"),&id)||
       !yyjson_is_str(yyjson_obj_get(v,"name")))return NULL;
    yyjson_val *children=yyjson_obj_get(v,"children");
    if(children&&!yyjson_is_arr(children))return NULL;
    yyjson_mut_val *copy=yyjson_val_mut_copy(out,v),*arr=yyjson_mut_arr(out);
    if(!copy||!arr)return NULL;
    if(children){
        size_t i,max;yyjson_val *child;
        yyjson_arr_foreach(children,i,max,child){
            yyjson_mut_val *item=node(out,child,depth+1U);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
    }
    return yyjson_mut_obj_put(copy,yyjson_mut_str(out,"children"),arr)?copy:NULL;
}
static yyjson_mut_val *types(yyjson_mut_doc *out,yyjson_val *data){
    yyjson_val *source=yyjson_obj_get(yyjson_obj_get(data,"data"),"typelist");
    yyjson_mut_val *arr=yyjson_mut_arr(out),*obj=yyjson_mut_obj(out);
    if(!arr||!obj)return NULL;
    if(yyjson_is_arr(source)){
        size_t i,max;yyjson_val *entry;
        yyjson_arr_foreach(source,i,max,entry){
            yyjson_mut_val *item=node(out,entry,0);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
    }
    return yyjson_mut_obj_add_val(out,obj,"typelist",arr)?obj:NULL;
}
static yyjson_mut_val *optional(yyjson_mut_doc *out,yyjson_val *value){
    if(yyjson_is_str(value)&&yyjson_get_len(value))
        return yyjson_mut_strncpy(out,yyjson_get_str(value),yyjson_get_len(value));
    if(yyjson_is_num(value)){
        size_t n=0;char *s=yyjson_val_write(value,0U,&n);
        if(!s)return NULL;
        yyjson_mut_val *v=(n==1U&&s[0]=='0')?yyjson_mut_null(out):yyjson_mut_strncpy(out,s,n);
        free(s);return v;
    }
    return yyjson_mut_null(out);
}
static bool string_i64(yyjson_val *v,int64_t *out){
    if(i64(v,out))return true;
    if(!yyjson_is_str(v))return false;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v),start=0;
    if(!n)return false;
    if(s[0]=='+'||s[0]=='-')start=1U;
    if(start==n)return false;
    for(size_t i=start;i<n;i++)if(s[i]<'0'||s[i]>'9')return false;
    char *end=NULL;errno=0;intmax_t value=strtoimax(s,&end,10);
    if(errno||end!=s+n||value<INT64_MIN||value>INT64_MAX)return false;
    *out=(int64_t)value;return true;
}
static yyjson_mut_val *me(yyjson_mut_doc *out,yyjson_val *data){
    yyjson_val *row=yyjson_obj_get(data,"data");
    int64_t mid;size_t start,n;
    yyjson_val *name=yyjson_obj_get(row,"uname");
    if(!yyjson_is_obj(row)||!string_i64(yyjson_obj_get(row,"mid"),&mid)||mid<=0||
       !yyjson_is_str(name)||!vr_management_trim_unicode_space(yyjson_get_str(name),yyjson_get_len(name),&start,&n)||!n)return NULL;
    yyjson_mut_val *obj=yyjson_mut_obj(out);
    if(!obj||!yyjson_mut_obj_add_sint(out,obj,"mid",mid)||
       !yyjson_mut_obj_add_val(out,obj,"uname",yyjson_mut_strncpy(out,yyjson_get_str(name)+start,n)))return NULL;
    const char *keys[]={"userid","sign","rank"};
    for(size_t i=0;i<3;i++){
        yyjson_mut_val *v=optional(out,yyjson_obj_get(row,keys[i]));
        if(!v||!yyjson_mut_obj_add_val(out,obj,keys[i],v))return NULL;
    }
    return obj;
}
int vr_bilibili_metadata_read(vr_db_pool *db,bool categories,const atomic_bool *cancelled,
                              const atomic_bool *stopping,int64_t deadline_ms,char **response,vr_error *e){
    control c={cancelled,stopping,deadline_ms};
    char *cookie=NULL,*canonical=NULL;size_t n=0,canonical_n=0;int status=500;
    CURLU *url=NULL;capture body={0};vr_json_document *parsed=NULL;
    yyjson_doc *plain=NULL;yyjson_mut_doc *out=NULL;
    *response=NULL;
    if(stopped(&c)){status=502;goto done;}
    if(!vr_bilibili_cookie_header(db,&cookie,&n,e)){
        status=e->code==VR_ERROR_INVALID_ARGUMENT?400:e->code==VR_ERROR_UNAVAILABLE?502:500;goto done;
    }
    if(stopped(&c)){status=502;goto done;}
    if(!n){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili Cookie is missing");status=400;goto done;}
    if(!vr_curl_runtime_init(e)){status=502;goto done;}
    url=endpoint(categories,e);
    if(!url){status=e->code==VR_ERROR_INVALID_ARGUMENT?400:500;goto done;}
    if(!fetch(url,cookie,&body,&c,e)||stopped(&c)){status=502;goto done;}
    vr_secret_compat_free(cookie,n);cookie=NULL;n=0;
    if(!vr_json_parse(body.data,body.size,RESPONSE_LIMIT,&parsed,e)||
       !vr_json_write_canonical(parsed,RESPONSE_LIMIT,&canonical,&canonical_n,e)||
       !(plain=yyjson_read(canonical,canonical_n,0U))){status=502;goto done;}
    yyjson_val *root=yyjson_doc_get_root(plain);int64_t code;
    if(!i64(yyjson_obj_get(root,"code"),&code)||code!=0){status=categories?502:401;goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *result=categories?types(out,root):me(out,root);
    if(!result){status=502;goto done;}
    yyjson_mut_doc_set_root(out,result);
    *response=yyjson_mut_write(out,0U,NULL);
    if(!*response)goto done;
    status=200;
done:
    vr_secret_compat_free(cookie,n);if(url)curl_url_cleanup(url);free(body.data);free(canonical);
    vr_json_document_free(parsed);yyjson_doc_free(plain);yyjson_mut_doc_free(out);return status;
}
