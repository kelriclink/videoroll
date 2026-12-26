#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_model_proxy_execution.h"
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/hf_snapshot_transport.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#if defined(VR_WITH_MODEL_PROXY_PROVIDER_TESTS) || (defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1)
#define VR_MODEL_PROXY_CORE 1
#endif
#ifdef VR_MODEL_PROXY_CORE
#include <curl/curl.h>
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
static bool host_allowed(const char *url,bool *classified){
    *classified=false;
    CURLU *u=curl_url();char *scheme=NULL,*host=NULL;bool ok=false;
    if(!u||curl_url_set(u,CURLUPART_URL,url,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK)goto done;
    if(strcmp(scheme,"http")&&strcmp(scheme,"https"))goto done;
    /* CURLU and Rust Url differ on unusual URI spellings. Only report a
     * negative host verdict for an ordinary HTTP(S) DNS spelling. */
    const char *authority=strstr(url,"://");
    if(!authority||!host[0])goto done;
    authority+=3;
    size_t host_n=strlen(host),authority_n=strcspn(authority,"/");
    if(authority_n<host_n||strncasecmp(authority,host,host_n)||
       (authority_n>host_n&&authority[host_n]!=':'))goto done;
    for(size_t i=0;i<host_n;++i) {
        unsigned char c=(unsigned char)host[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='.'||c=='-'))goto done;
    }
    *classified=true;
    size_t n=strlen(host);while(n&&host[n-1U]=='.')--n;
    size_t suffix=strlen("huggingface.co");
    ok=n>=suffix&&!strncasecmp(host+n-suffix,"huggingface.co",suffix)&&
        (n==suffix||host[n-suffix-1U]=='.');
done:curl_free(scheme);curl_free(host);if(u)curl_url_cleanup(u);return ok;
}
/* Rust view() trims Unicode whitespace, then truncates to 2048 chars.
 * A nonempty trimmed string remains nonempty after truncation. Project
 * only the boolean (missing/nonstring defaults to empty), not the proxy
 * string which can itself contain credentials. No provider/env key reads. */
static bool saved_direct(vr_db_pool *db,const atomic_bool *cancel,bool *direct){
    *direct=false;
    if(!db||(cancel&&atomic_load(cancel)))return false;
    static const char sql[]=
        "WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM public.app_settings "
        "WHERE key='subtitle.asr'),'null'::jsonb) AS v) "
        "SELECT (CASE WHEN octet_length(v::text)>4194304 THEN NULL "
        "WHEN jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') "
        "OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') "
        "OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') "
        "OR jsonb_path_exists(v,'lax $.**.\"$serde_json::private::RawValue\"') THEN NULL "
        "WHEN jsonb_typeof(v->'model_download_proxy')='string' "
        "THEN btrim(v->>'model_download_proxy',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680"
        "\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')='' "
        "ELSE true END)::text FROM raw";
    vr_db_result *rows=NULL;vr_db_transaction *tx=NULL;vr_error e={0};size_t n=0;
    bool ok=false;
    /* Off-reactor is not by itself a deadline. Limit the read transaction
     * and never issue the probe after an unacknowledged rollback. */
    if(!vr_db_transaction_begin(db,&tx,&e)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&rows,&e))goto done;
    vr_db_result_free(rows);rows=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&rows,&e))goto done;
    vr_db_result_free(rows);rows=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,&rows,&e))goto done;
    vr_db_result_free(rows);rows=NULL;
    if((cancel&&atomic_load(cancel))||!vr_db_transaction_query(tx,sql,0,NULL,&rows,&e)||
       vr_db_result_rows(rows)!=1U||vr_db_result_columns(rows)!=1U)goto done;
    if(vr_db_result_is_null(rows,0,0)){
        /* Full stored Value did not satisfy the bounded decode envelope. */
        ok=true;goto done;
    }
    const char *value=vr_db_result_value(rows,0,0,&n);
    ok=value&&((n==4U&&!memcmp(value,"true",4U))||(n==5U&&!memcmp(value,"false",5U)));
    if(ok)*direct=n==4U;
done:
    vr_db_result_free(rows);
    if(tx&&!vr_db_transaction_rollback_checked(tx))ok=false;
    return ok&&(!cancel||!atomic_load(cancel));
}
static int dto(const char *url,const char *proxy,bool has_status,long status,uint64_t elapsed,
               const char *error,char **response){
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
#endif

static int execute(const char *body,size_t length,
    const char *saved_proxy,vr_db_pool *db,const atomic_bool *cancel,char **response,bool *plain){
    if(!response||!plain)return 500;
    *response=NULL;*plain=false;
#ifndef VR_MODEL_PROXY_CORE
    (void)body;(void)length;(void)saved_proxy;(void)db;(void)cancel;
    *response=strdup("{\"detail\":\"model proxy transport is not qualified\"}");return *response?501:500;
#else
    bool qualified=false;
    int rc=vr_subtitle_model_proxy_test_qualify(body,length,cancel,response,plain,&qualified);
    if(rc!=501||!qualified)return rc;
    free(*response);*response=NULL;
    char *copy=calloc(1U,length+YYJSON_PADDING_SIZE),*url=NULL,*proxy=NULL;
    yyjson_doc *doc=NULL;vr_hf_result probe={0};vr_error e={0};rc=501;
    if(!copy||(cancel&&atomic_load(cancel)))goto done;
    memcpy(copy,body,length);doc=yyjson_read_opts(copy,length,YYJSON_READ_INSITU|YYJSON_READ_NUMBER_AS_RAW,NULL,NULL);
    if(!doc)goto done;
    yyjson_val *root=yyjson_doc_get_root(doc);
    yyjson_val *url_value=yyjson_is_arr(root)?yyjson_arr_get(root,1U):yyjson_obj_get(root,"url");
    yyjson_val *proxy_value=yyjson_is_arr(root)?yyjson_arr_get(root,0U):yyjson_obj_get(root,"proxy");
    url=trim(url_value,"");proxy=trim(proxy_value,"");
    if(!url||!proxy)goto done;
    if(!*url){free(url);url=strdup("https://huggingface.co/robots.txt");if(!url)goto done;}
    if(!safe_echo(url)||!safe_echo(proxy))goto done;
    bool classified=false;
    bool allowed=host_allowed(url,&classified);
    if(!classified)goto done;
    if(!allowed){
        /* Rust evaluates URL host before reading persisted proxy. */
        if(*proxy)goto done; /* never echo arbitrary proxy credential text */
        rc=dto(url,proxy,false,0,0,"model proxy test URL must be an HTTP(S) huggingface.co URL",response);goto done;
    }
    if(!yyjson_is_str(proxy_value)){
        if(db){
            bool direct=false;
            if(!saved_direct(db,cancel,&direct)){rc=500;goto done;}
            if(!direct)goto done;
        }else{
            if(!saved_proxy)goto done;
            free(proxy);proxy=trim(NULL,saved_proxy);if(!proxy||!safe_echo(proxy))goto done;
        }
    }
    /* A proxy can resolve a permitted HF name to private targets and may
     * receive credentials. Direct socket pinning proves only direct egress.
     * Hold every nonempty selected proxy rather than bypass or silently
     * use a direct connection. Plain HTTP accepted by Rust also held. */
    if(*proxy)goto done;
    if(strncmp(url,"https://",8U))goto done;
    if(!vr_hf_probe_get(url,cancel,&probe,&e))goto done;
    if(cancel&&atomic_load(cancel))goto done;
    if(probe.has_status&&probe.headers_complete)
        rc=dto(url,NULL,true,probe.status,probe.elapsed_ms,NULL,response);
    else if(probe.attempted&&!probe.has_status)
        rc=dto(url,NULL,false,0,probe.elapsed_ms,"model proxy test transport failed",response);
done:
    vr_hf_result_clear(&probe);
    if(proxy){vr_crypto_clear(proxy,strlen(proxy));free(proxy);}
    free(url);yyjson_doc_free(doc);if(copy){vr_crypto_clear(copy,length+YYJSON_PADDING_SIZE);free(copy);}
    if(cancel&&atomic_load(cancel)){free(*response);*response=NULL;rc=503;}
    if(!*response){*response=strdup(rc==503?"{\"detail\":\"model proxy test interrupted\"}":
        rc==500?"{\"detail\":\"internal server error\"}":"{\"detail\":\"model proxy destination or transport is not qualified\"}");
        if(!*response)rc=500;}
    return rc;
#endif
}

int vr_subtitle_model_proxy_execute_snapshot(const char *body,size_t length,
    const char *saved_proxy,const atomic_bool *cancel,char **response,bool *plain){
    return execute(body,length,saved_proxy,NULL,cancel,response,plain);
}
int vr_subtitle_model_proxy_diagnostic_run(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain){
#ifdef VR_WITH_MODEL_PROXY_PROVIDER_TESTS
    return execute(body,length,NULL,db,cancel,response,plain);
#else
    (void)db;return vr_subtitle_model_proxy_test_preflight(body,length,cancel,response,plain);
#endif
}
