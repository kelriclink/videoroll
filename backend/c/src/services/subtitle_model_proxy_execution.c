#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_model_proxy_execution.h"
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/curl_runtime.h"
#include "subtitle_model_proxy_private.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <time.h>

static bool safe_echo(const char *s){
    /* Never reflect credential-bearing URI, query/fragment or controls.
     * Rust returns these strings verbatim; deliberately hold that subset. */
    if(!s||strlen(s)>2048U||strchr(s,'@')||strchr(s,'?')||strchr(s,'#'))return false;
    const char *authority=strstr(s,"://");
    if(authority){authority+=3;if(memchr(authority,'%',strcspn(authority,"/")))return false;}
    for(const unsigned char *p=(const unsigned char *)s;*p;++p)
        if(*p<=0x20U||*p>=0x7fU||*p=='\\')return false;
    return true;
}
static char *trim(yyjson_val *v,const char *fallback){
    const char *s=yyjson_get_str(v);size_t n=s?yyjson_get_len(v):strlen(fallback),off=0,len=0;
    if(!s)s=fallback;
    if(memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&off,&len))return NULL;
    return strndup(s+off,len);
}
static bool host_allowed(const char *url,unsigned *port){
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL,*port_text=NULL;bool ok=false;
    if(!u||strlen(url)>8192U||!strstr(url,"://"))goto done;
    for(const unsigned char *p=(const unsigned char *)url;*p;++p)
        if(*p<=0x20U||*p>=0x7fU||*p==92U)goto done;
    if(curl_url_set(u,CURLUPART_URL,url,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK)goto done;
    if(!strcmp(scheme,"http"))*port=80U;
    else if(!strcmp(scheme,"https"))*port=443U;
    else goto done;
    CURLUcode result=curl_url_get(u,CURLUPART_PORT,&port_text,0);
    if(result!=CURLUE_NO_PORT&&(result!=CURLUE_OK||strtoul(port_text,NULL,10)!=*port))goto done;
    size_t n=strlen(host);while(n&&host[n-1U]=='.')--n;
    size_t suffix=strlen("huggingface.co");
    ok=n>=suffix&&!strncasecmp(host+n-suffix,"huggingface.co",suffix)&&
        (n==suffix||host[n-suffix-1U]=='.');
done:curl_free(scheme);curl_free(host);curl_free(port_text);if(u)curl_url_cleanup(u);return ok;
}
static int dto(const char *url,const char *proxy,bool has_status,long status,uint64_t elapsed,
               const char *error,char **response){
    if(!safe_echo(url))url="[redacted URL]";
    if(proxy&&*proxy&&(!safe_echo(proxy)||!vr_model_proxy_valid(proxy)))proxy="[redacted proxy]";
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL;
    bool ok=o&&yyjson_mut_obj_add_bool(d,o,"ok",has_status&&status<400)&&
        yyjson_mut_obj_add_strcpy(d,o,"url",url)&&
        (proxy&&*proxy?yyjson_mut_obj_add_strcpy(d,o,"used_proxy",proxy):yyjson_mut_obj_add_null(d,o,"used_proxy"))&&
        (has_status?yyjson_mut_obj_add_uint(d,o,"status_code",(uint64_t)status):yyjson_mut_obj_add_null(d,o,"status_code"))&&
        yyjson_mut_obj_add_uint(d,o,"elapsed_ms",elapsed)&&
        (error?yyjson_mut_obj_add_strcpy(d,o,"error",error):yyjson_mut_obj_add_null(d,o,"error"));
    if(ok)yyjson_mut_doc_set_root(d,o);
    *response=ok?yyjson_mut_write(d,0,NULL):NULL;yyjson_mut_doc_free(d);
    return *response?200:500;
}
static uint64_t probe_ms(void) {
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) ? 0U :
        (uint64_t)t.tv_sec * 1000U + (uint64_t)t.tv_nsec / 1000000U;
}

typedef struct {
    const atomic_bool *cancel;
    size_t bytes;
    long status;
    bool complete;
} probe_headers;

static size_t probe_header(char *p, size_t size, size_t count, void *arg) {
    probe_headers *h = arg;
    if ((h->cancel && atomic_load(h->cancel)) || (size && count > SIZE_MAX / size)) return 0;
    size_t n = size * count;
    if (n > 128U * 1024U - h->bytes) return 0;
    h->bytes += n;
    if (n >= 13U && (!memcmp(p,"HTTP/1.1 ",9U) || !memcmp(p,"HTTP/1.0 ",9U))) {
        h->status = 0;
        for (size_t i = 9U; i <= 11U; ++i) {
            if (p[i] < '0' || p[i] > '9') return 0;
            h->status = h->status * 10 + p[i] - '0';
        }
    } else if (n == 2U && !memcmp(p,"\r\n",2U)) {
        if (h->status >= 200L && h->status <= 599L) { h->complete = true; return 0; }
        if (h->status <= 101L || h->status >= 200L) return 0;
        h->status = 0L;
    }
    return n;
}
static size_t probe_body(char *p, size_t size, size_t count, void *arg) {
    (void)p; (void)size; (void)count; (void)arg;
    return 0U;
}
static int probe_progress(void *arg, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    const probe_headers *h = arg;
    return h->cancel && atomic_load(h->cancel);
}
static long probe(const char *url, const char *proxy, unsigned port, const atomic_bool *cancel) {
    vr_error e = {0};
    if ((cancel && atomic_load(cancel)) || !vr_curl_runtime_init(&e)) return 0L;
    CURL *curl = curl_easy_init();
    if (!curl) return 0L;
    probe_headers h = {.cancel = cancel};
    long status = 0L, observed = 0L;
    bool proxied = proxy && *proxy;
    unsigned socket_port = proxied ? 0U : port;
#define OPT(k, v) do { if (curl_easy_setopt(curl, k, v) != CURLE_OK) goto done; } while (0)
    OPT(CURLOPT_URL, url);
    OPT(CURLOPT_PROTOCOLS_STR, "https,http");
    OPT(CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    OPT(CURLOPT_FOLLOWLOCATION, 0L);
    OPT(CURLOPT_PROXY, proxied ? proxy : "");
    OPT(CURLOPT_NOPROXY, proxied ? "" : "*");
    OPT(CURLOPT_HTTPPROXYTUNNEL, 1L);
    OPT(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    OPT(CURLOPT_OPENSOCKETFUNCTION, vr_model_public_socket);
    OPT(CURLOPT_OPENSOCKETDATA, &socket_port);
    OPT(CURLOPT_SSL_VERIFYPEER, 1L);
    OPT(CURLOPT_SSL_VERIFYHOST, 2L);
    OPT(CURLOPT_PROXY_SSL_VERIFYPEER, 1L);
    OPT(CURLOPT_PROXY_SSL_VERIFYHOST, 2L);
    OPT(CURLOPT_NOSIGNAL, 1L);
    OPT(CURLOPT_TIMEOUT_MS, 20000L);
    OPT(CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    OPT(CURLOPT_NOPROGRESS, 0L);
    OPT(CURLOPT_XFERINFOFUNCTION, probe_progress);
    OPT(CURLOPT_XFERINFODATA, &h);
    OPT(CURLOPT_HEADERFUNCTION, probe_header);
    OPT(CURLOPT_HEADERDATA, &h);
    OPT(CURLOPT_WRITEFUNCTION, probe_body);
#undef OPT
    CURLcode result = curl_easy_perform(curl);
    if ((result == CURLE_WRITE_ERROR || result == CURLE_OK) && h.complete &&
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &observed) == CURLE_OK && h.status == observed)
        status = observed;
done:
    curl_easy_cleanup(curl);
    return status;
}
static int execute(const char *body,size_t length,const char *saved_proxy,vr_db_pool *db,
                   const atomic_bool *cancel,char **response,bool *plain){
    if(!response||!plain)return 500;
    bool qualified=false;
    int rc=vr_subtitle_model_proxy_test_qualify(body,length,cancel,response,plain,&qualified);
    if(!qualified)return rc;
    free(*response);*response=NULL;
    char *copy=calloc(1U,length+YYJSON_PADDING_SIZE),*url=NULL,*proxy=NULL;
    yyjson_doc *doc=NULL;
    rc=500;
    if(!copy||(cancel&&atomic_load(cancel)))goto done;
    memcpy(copy,body,length);
    doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,NULL);
    if(!doc)goto done;
    yyjson_val *root=yyjson_doc_get_root(doc);
    yyjson_val *url_value=yyjson_is_arr(root)?yyjson_arr_get(root,1U):yyjson_obj_get(root,"url");
    yyjson_val *proxy_value=yyjson_is_arr(root)?yyjson_arr_get(root,0U):yyjson_obj_get(root,"proxy");
    url=trim(url_value,"");proxy=trim(proxy_value,"");
    if(url&&!*url){free(url);url=strdup("https://huggingface.co/robots.txt");}
    unsigned port=0;
    if(!url||!host_allowed(url,&port)){
        rc=dto(url,proxy,false,0,0,"model proxy test URL must be an HTTP(S) huggingface.co URL on its default port",response);
        goto done;
    }
    if(!proxy){
        rc=dto(url,"[redacted proxy]",false,0,0,"invalid model download proxy",response);
        goto done;
    }
    if(!yyjson_is_str(proxy_value)){
        free(proxy);proxy=NULL;
        if(db){
            int selected=vr_model_proxy_read(db,NULL,cancel,&proxy);
            if(selected==400)rc=dto(url,"[redacted proxy]",false,0,0,"invalid model download proxy",response);
            if(selected!=200)goto done;
        }else if(saved_proxy){
            proxy=trim(NULL,saved_proxy);
            if(!proxy)goto done;
        }else{
            rc=dto(url,NULL,false,0,0,"model download proxy settings are unavailable",response);
            goto done;
        }
    }
    if(!vr_model_proxy_valid(proxy)){
        rc=dto(url,proxy,false,0,0,"invalid model download proxy",response);
        goto done;
    }
    uint64_t start=probe_ms();
    long status=probe(url,proxy,port,cancel);
    uint64_t end=probe_ms();
    rc=dto(url,proxy,status>0,status,end>=start?end-start:0U,status?NULL:"model proxy test transport failed",response);
done:
    if(proxy){vr_crypto_clear(proxy,strlen(proxy));free(proxy);}
    if(url){vr_crypto_clear(url,strlen(url));free(url);}
    yyjson_doc_free(doc);
    if(copy){vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);}
    if(cancel&&atomic_load(cancel)){free(*response);*response=NULL;rc=503;}
    if(!*response){*response=strdup(rc==503?"{\"detail\":\"model proxy test interrupted\"}":
        "{\"detail\":\"internal server error\"}");if(!*response)rc=500;}
    return rc;
}

int vr_subtitle_model_proxy_execute_snapshot(const char *body,size_t length,
    const char *saved_proxy,const atomic_bool *cancel,char **response,bool *plain){
    return execute(body,length,saved_proxy,NULL,cancel,response,plain);
}
int vr_subtitle_model_proxy_diagnostic_run(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain){
    return execute(body,length,NULL,db,cancel,response,plain);
}
