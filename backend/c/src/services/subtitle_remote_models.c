#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_remote_models.h"
#include "videoroll/subtitle_diagnostic_transport.h"
#include "videoroll/hf_snapshot_transport.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/catalog_dns.h"
#include <curl/curl.h>
#include <errno.h>
#include <time.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/utf8.h>
#include "videoroll/secret_compat.h"
#include "yyjson.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#define CATALOG_FRAME_MAX 2097152U
#define BASE_MAX 2048U
static int reply(char **out,int code,const char *detail) {
    *out=NULL;
    size_t n=strlen(detail)+15U;
    *out=malloc(n);
    if(!*out)return 500;
    (void)snprintf(*out,n,"{\"detail\":\"%s\"}",detail);return code;
}
static bool present(const char *s,size_t n) {
    size_t offset=0,len=0;
    return s && vr_management_trim_unicode_space(s,n,&offset,&len) && len!=0;
}
static bool raw_clean(const char *raw,size_t n) {
    for(size_t i=0;i<n;i++) {
        unsigned char c=(unsigned char)raw[i];
        if(c<=0x20U || c>=0x7fU || c=='\\')return false;
    }
    return true;
}
static bool test_enabled(void) {
#ifdef VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK
    const char *v=getenv("VIDEOROLL_V2_ALLOW_TEST_MODEL_CATALOG_LOOPBACK");
    return v && (!strcmp(v,"1")||!strcmp(v,"true"));
#else
    return false;
#endif
}
typedef struct {
    char *url;
    char host[254];
    uint16_t port;
    bool mock,literal;
    vr_catalog_addresses addresses;
} catalog_target;
/* Same parser and address policy as the original GET catalog. The caller
 * chooses whether the existing catalog-only test mock may be admitted. */
static int endpoint_raw(const char *raw,bool allow_catalog_mock,catalog_target *target,const char **detail) {
    memset(target,0,sizeof(*target));
    CURLU *u=curl_url();
    char *scheme=NULL,*host=NULL,*part=NULL,*normalized=NULL;
    int status=400;
    *detail="invalid input: remote model URL invalid";
    if(!u || curl_url_set(u,CURLUPART_URL,raw,CURLU_DISALLOW_USER)!=CURLUE_OK) {
        const char *auth=strstr(raw,"://");
        if(auth && memchr(auth+3,'@',strcspn(auth+3,"/?#")))
            *detail="invalid input: remote model URL must not contain credentials, query or fragment";
        goto done;
    }
    if(curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK ||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK || !*host)
        goto done;
    *detail="invalid input: remote model URL must not contain credentials, query or fragment";
    if((strcmp(scheme,"http") && strcmp(scheme,"https")) ||
       strchr(raw,'?') || strchr(raw,'#'))goto done;
    /* No percent aliases or userinfo in authority. Test build will only
     * transport an exact original literal 127.0.0.1, never a DNS name,
     * alternate numeric spelling, or caller-controlled redirect. */
    const char *authority=strstr(raw,"://");
    if(!authority)goto done;
    authority+=3;
    size_t alen=strcspn(authority,"/");
    if(memchr(authority,'@',alen)||memchr(authority,'%',alen))goto done;
    size_t hostlen=strlen(host);
    if(host[0]=='[') {
        if(hostlen<3U||host[hostlen-1]!=']'||hostlen-2U>=sizeof(target->host))goto done;
        memcpy(target->host,host+1,hostlen-2U);target->host[hostlen-2U]=0;
    }else{
        if(!hostlen||hostlen>=sizeof(target->host))goto done;
        memcpy(target->host,host,hostlen+1U);
    }
    if(curl_url_get(u,CURLUPART_PORT,&part,CURLU_DEFAULT_PORT)!=CURLUE_OK||!part)goto done;
    char *portend=NULL;unsigned long port=strtoul(part,&portend,10);
    if(!portend||*portend||!port||port>65535UL){*detail="invalid input: remote model port invalid";goto done;}
    target->port=(uint16_t)port;
    vr_catalog_address address;
    target->literal=vr_catalog_numeric(target->host,&address);
    bool exact_mock=!strcmp(host,"127.0.0.1")&&alen>=9U&&
        !memcmp(authority,"127.0.0.1",9U)&&(alen==9U||authority[9]==':');
    if(!strcmp(scheme,"http")) {
        if(!allow_catalog_mock||!test_enabled()||!target->literal||!exact_mock){
            *detail="invalid input: remote model catalog requires HTTPS public origin";goto done;
        }
        target->mock=true;
    }else if(target->literal&&!vr_catalog_public(&address)){
        *detail="invalid input: remote model address is not permitted";goto done;
    }
    if(target->literal){target->addresses.result=VR_CATALOG_DNS_OK;target->addresses.count=1U;target->addresses.addresses[0]=address;}
    if(curl_url_get(u,CURLUPART_URL,&normalized,0)!=CURLUE_OK)goto done;
    target->url=strdup(normalized);
    status=target->url?200:500;*detail="internal server error";
done:
    curl_free(scheme);curl_free(host);curl_free(part);curl_free(normalized);
    if(u)curl_url_cleanup(u);
    return status;
}
static int endpoint(const char *base,size_t n,catalog_target *target,const char **detail) {
    memset(target,0,sizeof(*target));
    if(n>BASE_MAX || !present(base,n)){*detail="invalid input: remote provider URL invalid";return 400;}
    if(!raw_clean(base,n)){*detail="invalid input: remote model URL invalid";return 400;}
    while(n && base[n-1]=='/')--n;
    bool v1=n>=3U && !memcmp(base+n-3U,"/v1",3U);
    char raw[BASE_MAX+16U];
    (void)snprintf(raw,sizeof(raw),"%.*s%s",(int)n,base,v1?"/models":"/v1/models");
    return endpoint_raw(raw,true,target,detail);
}
/* The same bounded response/parser/credential path serves normal HTTPS
 * and explicitly compiled literal loopback fixtures. */
typedef struct {char *data;size_t n,limit;bool overflow;const atomic_bool *cancel;} body;
static size_t receive(char *p,size_t size,size_t nmemb,void *opaque) {
    body *b=opaque;
    if(size && nmemb>SIZE_MAX/size)return 0;
    size_t n=size*nmemb;
    size_t limit=b->limit?b->limit:CATALOG_FRAME_MAX;
    if(b->n>limit||n>limit-b->n){b->overflow=true;return 0;}
    if(b->cancel && atomic_load(b->cancel))return 0;
    memcpy(b->data+b->n,p,n);b->n+=n;return n;
}
static int progress(void *o,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
    (void)a;(void)b;(void)c;(void)d;body *buffer=o;
    return buffer->cancel&&atomic_load(buffer->cancel);
}
static bool bounded_depth(const char *p,size_t n) {
    bool quoted=false,escaped=false;unsigned depth=0;
    for(size_t i=0;i<n;i++) {
        if(quoted){if(escaped)escaped=false;else if(p[i]=='\\')escaped=true;else if(p[i]=='"')quoted=false;}
        else if(p[i]=='"')quoted=true;
        else if(p[i]=='{'||p[i]=='['){if(++depth>127U)return false;}
        else if(p[i]=='}'||p[i]==']'){if(!depth)return false;--depth;}
    }
    return !quoted&&!depth;
}
static yyjson_val *last(yyjson_val *obj,const char *key) {
    yyjson_obj_iter it;
    if(!yyjson_obj_iter_init(obj,&it))return NULL;
    size_t n=strlen(key);yyjson_val *k,*v=NULL;
    while((k=yyjson_obj_iter_next(&it))!=NULL)
        if(yyjson_get_len(k)==n&&!memcmp(yyjson_get_str(k),key,n))v=yyjson_obj_iter_get_val(k);
    return v;
}
static uint64_t positive(yyjson_val *v) {
    uint64_t n=0;
    if(yyjson_is_uint(v))n=yyjson_get_uint(v);
    else if(yyjson_is_sint(v)&&yyjson_get_sint(v)>0)n=(uint64_t)yyjson_get_sint(v);
    else if(yyjson_is_str(v)) {
        const char *p=yyjson_get_str(v);size_t len=yyjson_get_len(v);
        if(!len||len>16U)return 0;
        for(size_t i=0;i<len;i++){if(p[i]<'0'||p[i]>'9')return 0;n=n*10U+(unsigned)(p[i]-'0');}
    }
    return n<=9007199254740991ULL?n:0;
}
static uint64_t first(yyjson_val **values,size_t n) {
    for(size_t i=0;i<n;i++){uint64_t v=positive(values[i]);if(v)return v;}return 0;
}
typedef struct {const char *id;size_t n,order;uint64_t context,output;} model;
static int model_key(const model *a,const model *b) {
    size_t n=a->n<b->n?a->n:b->n;
    int c=memcmp(a->id,b->id,n);return c?c:a->n<b->n?-1:a->n>b->n?1:0;
}
static int model_cmp(const void *a,const void *b) {
    const model *x=a,*y=b;int c=model_key(x,y);
    return c?c:x->order<y->order?-1:x->order>y->order?1:0;
}
static bool valid_id(yyjson_val *v) {
    if(!yyjson_is_str(v)||!yyjson_get_len(v)||yyjson_get_len(v)>1024U)return false;
    int32_t i=0,n=(int32_t)yyjson_get_len(v);size_t count=0;
    const uint8_t *text=(const uint8_t *)yyjson_get_str(v);
    while(i<n){UChar32 cp;U8_NEXT(text,i,n,cp);if(cp<0||++count>256U)return false;}
    return true;
}
static int parse_models(const char *bytes,size_t n,char **response) {
    if(!bounded_depth(bytes,n))return reply(response,502,"upstream temporarily unavailable");
    yyjson_doc *doc=yyjson_read(bytes,n,0);
    if(!doc)return reply(response,502,"upstream temporarily unavailable");
    yyjson_val *data=last(yyjson_doc_get_root(doc),"data");
    if(!yyjson_is_arr(data)){yyjson_doc_free(doc);return reply(response,400,"invalid input: remote model API did not return OpenAI /models format");}
    model items[500];size_t count=0,i=0;
    yyjson_arr_iter it;yyjson_arr_iter_init(data,&it);yyjson_val *row;
    while(i<500U && (row=yyjson_arr_iter_next(&it))!=NULL) {
        size_t order=i++;yyjson_val *id=last(row,"id");
        if(!valid_id(id))continue;
        yyjson_val *meta=last(row,"top_provider");
        uint64_t ctx=first((yyjson_val *[]){last(meta,"context_length"),last(row,"context_length"),last(row,"context_window"),last(row,"max_model_len")},4);
        uint64_t out=first((yyjson_val *[]){last(meta,"max_completion_tokens"),last(row,"max_completion_tokens"),last(row,"max_output_tokens")},3);
        if(ctx&&out>=ctx)out=0;
        items[count++]=(model){yyjson_get_str(id),yyjson_get_len(id),order,ctx,out};
    }
    qsort(items,count,sizeof(*items),model_cmp);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=out?yyjson_mut_obj(out):NULL,*names=out?yyjson_mut_arr(out):NULL,*details=out?yyjson_mut_obj(out):NULL;
    bool ok=root&&names&&details&&yyjson_mut_obj_add_val(out,root,"models",names)&&yyjson_mut_obj_add_val(out,root,"details",details);
    if(ok)yyjson_mut_doc_set_root(out,root);
    for(size_t j=0,added=0;ok&&j<count&&added<200U;j++) {
        if(j&&model_key(&items[j-1],&items[j])==0)continue;
        model *m=&items[j];++added;
        yyjson_mut_val *name=yyjson_mut_strncpy(out,m->id,m->n);
        ok=name&&yyjson_mut_arr_append(names,name);
        if(ok&&(m->context||m->output)) {
            yyjson_mut_val *k=yyjson_mut_strncpy(out,m->id,m->n),*d=yyjson_mut_obj(out);
            ok=k&&d&&yyjson_mut_obj_add_val(out,d,"context_window",m->context?yyjson_mut_uint(out,m->context):yyjson_mut_null(out))&&
                yyjson_mut_obj_add_val(out,d,"max_output_tokens",m->output?yyjson_mut_uint(out,m->output):yyjson_mut_null(out))&&yyjson_mut_obj_add(details,k,d);
        }
    }
    *response=ok?yyjson_mut_write(out,0,NULL):NULL;
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);
    return *response?200:reply(response,500,"internal server error");
}
static bool pinned_address(const catalog_target *target,const struct curl_sockaddr *socket_address) {
    vr_catalog_address actual={0};uint16_t port=0;
    if(socket_address->family==AF_INET&&socket_address->addrlen==sizeof(struct sockaddr_in)){
        const struct sockaddr_in *v=(const struct sockaddr_in *)&socket_address->addr;
        actual.family=4U;memcpy(actual.bytes,&v->sin_addr,4U);port=ntohs(v->sin_port);
    }else if(socket_address->family==AF_INET6&&socket_address->addrlen==sizeof(struct sockaddr_in6)){
        const struct sockaddr_in6 *v=(const struct sockaddr_in6 *)&socket_address->addr;
        if(v->sin6_scope_id)return false;
        actual.family=6U;memcpy(actual.bytes,&v->sin6_addr,16U);port=ntohs(v->sin6_port);
    }else return false;
    if(port!=target->port||socket_address->socktype!=SOCK_STREAM||
       (!target->mock&&!vr_catalog_public(&actual)))return false;
    for(uint32_t i=0;i<target->addresses.count;++i)
        if(vr_catalog_address_equal(&actual,&target->addresses.addresses[i]))return true;
    return false;
}
static curl_socket_t opensocket(void *opaque,curlsocktype purpose,struct curl_sockaddr *address) {
    catalog_target *target=opaque;
    if(purpose!=CURLSOCKTYPE_IPCXN||!pinned_address(target,address))return CURL_SOCKET_BAD;
    return socket(address->family,address->socktype|SOCK_CLOEXEC,address->protocol);
}
static struct curl_slist *resolve_list(const catalog_target *target) {
    if(target->literal)return NULL;
    char entry[1200];int used=snprintf(entry,sizeof(entry),"%s:%u:",target->host,(unsigned)target->port);
    if(used<0||(size_t)used>=sizeof(entry))return NULL;
    for(uint32_t i=0;i<target->addresses.count;++i){
        const vr_catalog_address *a=&target->addresses.addresses[i];
        char ip[INET6_ADDRSTRLEN];
        if(!inet_ntop(a->family==4U?AF_INET:AF_INET6,a->bytes,ip,sizeof(ip)))return NULL;
        int n=snprintf(entry+(size_t)used,sizeof(entry)-(size_t)used,"%s%s%s%s",
            i?",":"",a->family==6U?"[":"",ip,a->family==6U?"]":"");
        if(n<0||(size_t)n>=sizeof(entry)-(size_t)used)return NULL;used+=n;
    }
    return curl_slist_append(NULL,entry);
}
static int fetch_catalog(catalog_target *target,const char *encoded,size_t enc_len,const atomic_bool *cancel,char **response,vr_error *e) {
    if(target->mock&&(!test_enabled()||strcmp(target->host,"127.0.0.1")||!target->literal))
        return reply(response,400,"invalid input: remote model catalog requires HTTPS public origin");
    if(!target->literal){
        /* Resolve before decoding the saved secret. All addresses from the
         * bounded, owned self-exec must pass independent public checks. */
        if(!vr_catalog_dns_resolve(target->host,target->port,cancel,&target->addresses))
            return reply(response,502,"upstream temporarily unavailable");
        if(target->addresses.result==VR_CATALOG_DNS_RESTRICTED)
            return reply(response,400,"invalid input: remote model DNS resolves to a restricted IP");
        if(target->addresses.result==VR_CATALOG_DNS_EXCESS)
            return reply(response,400,"invalid input: remote model DNS returned too many addresses");
        if(target->addresses.result==VR_CATALOG_DNS_EMPTY)
            return reply(response,400,"invalid input: remote model DNS returned no addresses");
        if(target->addresses.result!=VR_CATALOG_DNS_OK)
            return reply(response,502,"upstream temporarily unavailable");
    }
    if(!target->addresses.count||target->addresses.count>VR_CATALOG_DNS_MAX||
       (cancel&&atomic_load(cancel)))return reply(response,502,"upstream temporarily unavailable");
    for(uint32_t i=0;i<target->addresses.count;++i)
        if(!target->mock&&!vr_catalog_public(&target->addresses.addresses[i]))
            return reply(response,400,"invalid input: remote model address is not permitted");
    char *token=NULL;size_t token_n=0;
    if(!vr_secret_compat_decode(encoded,enc_len,&token,&token_n,e)) {
        return reply(response,e&&e->code==VR_ERROR_INVALID_ARGUMENT?400:502,e&&e->code==VR_ERROR_INVALID_ARGUMENT?"invalid input: stored credential is oversized":"upstream temporarily unavailable");
    }
    int code=502;const char *detail="upstream temporarily unavailable";
    char *header=NULL;
    CURL *curl=NULL;struct curl_slist *headers=NULL,*resolved=NULL;
    body b={.cancel=cancel};
    if(token_n && (token_n>16384U||memchr(token,'\r',token_n)||memchr(token,'\n',token_n))){
        code=400;detail="invalid input: invalid stored translation token";goto done;}
    if(token_n>8192U){code=400;detail="invalid input: stored provider token invalid";goto done;}
    for(size_t i=0;i<token_n;i++) {
        unsigned char c=(unsigned char)token[i];
        if((c<0x20U&&c!='\t')||c==0x7fU)goto done;
    }
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_curl_runtime_init(e))goto done;
    b.data=malloc(CATALOG_FRAME_MAX);
    curl=curl_easy_init();
    if(!curl||!b.data)goto done;
    if(token_n) {
        header=malloc(token_n+23U);
        if(!header)goto done;
        (void)snprintf(header,token_n+23U,"Authorization: Bearer %s",token);
        headers=curl_slist_append(NULL,header);
        if(!headers)goto done;
    }
#define OPT(k,v) if(curl_easy_setopt(curl,k,v)!=CURLE_OK)goto done
    if(!target->literal){resolved=resolve_list(target);if(!resolved)goto done;}
    OPT(CURLOPT_URL,target->url);
    OPT(CURLOPT_PROTOCOLS_STR,target->mock?"http":"https");
    OPT(CURLOPT_REDIR_PROTOCOLS_STR,target->mock?"http":"https");
    OPT(CURLOPT_FOLLOWLOCATION,0L);OPT(CURLOPT_PROXY,"");OPT(CURLOPT_NOPROXY,"*");
    OPT(CURLOPT_SSL_VERIFYPEER,1L);OPT(CURLOPT_SSL_VERIFYHOST,2L);
    OPT(CURLOPT_UNRESTRICTED_AUTH,0L);OPT(CURLOPT_FRESH_CONNECT,1L);
    OPT(CURLOPT_RESOLVE,resolved);OPT(CURLOPT_OPENSOCKETFUNCTION,opensocket);
    OPT(CURLOPT_OPENSOCKETDATA,target);
    OPT(CURLOPT_NOSIGNAL,1L);OPT(CURLOPT_HTTPGET,1L);OPT(CURLOPT_CONNECTTIMEOUT_MS,5000L);OPT(CURLOPT_TIMEOUT_MS,15000L);
    OPT(CURLOPT_HTTPHEADER,headers);OPT(CURLOPT_WRITEFUNCTION,receive);OPT(CURLOPT_WRITEDATA,&b);
    OPT(CURLOPT_NOPROGRESS,0L);OPT(CURLOPT_XFERINFOFUNCTION,progress);OPT(CURLOPT_XFERINFODATA,&b);
    OPT(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)CATALOG_FRAME_MAX);
#undef OPT
    CURLcode result=curl_easy_perform(curl);long http=0;
    (void)curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&http);
    if(http>=300&&http!=0){detail="upstream temporarily unavailable";goto done;}
    if(b.overflow||result==CURLE_FILESIZE_EXCEEDED){code=400;detail="invalid input: remote model catalog exceeds response budget";goto done;}
    if(result!=CURLE_OK){if(http>=200&&http<300)detail="upstream temporarily unavailable";goto done;}
    if(http<200||http>=300){detail="upstream temporarily unavailable";goto done;}
    code=parse_models(b.data,b.n,response);detail=NULL;
done:
    if(curl)curl_easy_cleanup(curl);
    curl_slist_free_all(resolved);
    if(headers){for(struct curl_slist *h=headers;h;h=h->next)vr_crypto_clear(h->data,strlen(h->data));curl_slist_free_all(headers);}
    if(header){vr_crypto_clear(header,strlen(header));free(header);}
    vr_secret_compat_free(token,token_n);free(b.data);
    return detail?reply(response,code,detail):code;
}
/* Unlike the projection-only query, original read_catalog deserializes the
 * entire JSONB Value. Bound materialization in PG; distinguish known serde
 * failures from conservative C-specific budgets. No raw catalog or arbitrary
 * URL/credential is returned. */
#define CATALOG_PROOF_SQL \
    "CASE WHEN octet_length(value_json::text)>2097152 THEN 'bounded' " \
    "WHEN jsonb_path_exists(value_json,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') " \
    "OR jsonb_path_exists(value_json,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN 'invalid' " \
    "WHEN jsonb_path_exists(value_json,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded' " \
    "ELSE 'ok' END"
#define CATALOG_CTE \
    "WITH raw AS MATERIALIZED (SELECT " CATALOG_PROOF_SQL " AS proof,value_json FROM app_settings WHERE key='subtitle.model_providers')," \
    " saved AS (SELECT CASE WHEN proof='ok' AND jsonb_typeof(value_json->'providers')='array' " \
    "THEN value_json->'providers' ELSE '[]'::jsonb END AS rows FROM raw)," \
    " candidates AS (SELECT item,ord FROM saved CROSS JOIN LATERAL jsonb_array_elements(rows) WITH ORDINALITY e(item,ord))," \
    " item AS (SELECT item FROM candidates WHERE jsonb_typeof(item->'id')='string' AND item->>'id'=$1 ORDER BY ord LIMIT 1)"
static int64_t catalog_now_ms(void) {
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool catalog_alive(const atomic_bool *cancel) {
    return !cancel||!atomic_load(cancel);
}
static bool catalog_lock(pthread_mutex_t *lane,const atomic_bool *cancel) {
    int64_t now=catalog_now_ms();
    if(!lane||now<0)return false;
    int64_t deadline=now+3000;
    while(catalog_alive(cancel)){
        int rc=pthread_mutex_trylock(lane);
        if(!rc)return true;
        now=catalog_now_ms();if(rc!=EBUSY||now<0||now>=deadline)return false;
        const struct timespec pause={.tv_nsec=10000000L};(void)nanosleep(&pause,NULL);
    }
    return false;
}
static bool catalog_set(vr_db_transaction *tx,const char *sql,vr_error *e) {
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
int vr_subtitle_remote_models_read(vr_db_pool *db,pthread_mutex_t *lane,const char *id,const atomic_bool *cancel,char **response,vr_error *error) {
    *response=NULL;
    if(!id||!*id||strlen(id)>128U)return reply(response,400,"invalid input: remote provider ID invalid");
    if(!catalog_alive(cancel))return reply(response,503,"remote model catalog interrupted or busy");
    static const char sql[]=CATALOG_CTE
        " SELECT COALESCE((SELECT proof FROM raw),'ok'),(SELECT count(*) FROM candidates)::text,"
        " EXISTS(SELECT 1 FROM item)::text,"
        " (SELECT CASE WHEN jsonb_typeof(item->'base_url')='string' THEN "
        " CASE WHEN octet_length(item->>'base_url')<=2048 THEN 'ok' ELSE 'long' END ELSE 'missing' END FROM item),"
        " (SELECT CASE WHEN jsonb_typeof(item->'base_url')='string' AND octet_length(item->>'base_url')<=2048 THEN item->>'base_url' END FROM item)";
    if(!catalog_lock(lane,cancel))return reply(response,503,"remote model catalog interrupted or busy");
    vr_db_result *r=NULL;
    vr_db_transaction *tx=NULL;
    int code=500;const char *detail="internal server error";catalog_target target={0};
    char *encoded=NULL;size_t encoded_n=0;
    if(!catalog_alive(cancel))goto interrupted;
    if(!vr_db_transaction_begin(db,&tx,error)||
       !catalog_set(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",error)||
       !catalog_set(tx,"SET LOCAL statement_timeout='3000ms'",error)||
       !vr_db_transaction_query(tx,sql,1,&id,&r,error))goto done;
    if(!catalog_alive(cancel))goto interrupted;
    size_t base_n=0;
    const char *proof=vr_db_result_value(r,0,0,NULL),
        *count=vr_db_result_value(r,0,1,NULL),*exists=vr_db_result_value(r,0,2,NULL),
        *base_state=vr_db_result_value(r,0,3,NULL),*base=vr_db_result_value(r,0,4,&base_n);
    if(!proof||!count||!exists)goto done;
    if(!strcmp(proof,"invalid"))goto done;
    if(strcmp(proof,"ok")){code=503;detail="remote model provider catalog exceeds qualified bounds";goto done;}
    if(strtoull(count,NULL,10)>200U){code=400;detail="invalid input: provider catalog exceeds configured limit";goto done;}
    if(strcmp(exists,"true")){code=400;detail="invalid input: save the provider before fetching remote models";goto done;}
    if(!base_state||!strcmp(base_state,"missing")){code=400;detail="invalid input: remote provider URL missing";goto done;}
    if(!strcmp(base_state,"long")){code=400;detail="invalid input: remote provider URL invalid";goto done;}
    if(strcmp(base_state,"ok")||!base)goto done;
    code=endpoint(base,base_n,&target,&detail);
    if(code==200) {
        /* Copy ciphertext only from the same read-only snapshot; decode
         * only after all destination proofs and releasing the DB lane. */
        static const char key_sql[]=CATALOG_CTE
            " SELECT CASE WHEN jsonb_typeof(item->'api_key_enc')='string' "
            "THEN item->>'api_key_enc' ELSE '' END FROM item";
        vr_db_result_free(r);r=NULL;
        if(!catalog_alive(cancel))goto interrupted;
        if(!vr_db_transaction_query(tx,key_sql,1,&id,&r,error)||vr_db_result_rows(r)!=1){
            code=500;detail="internal server error";goto done;
        }
        const char *enc=vr_db_result_value(r,0,0,&encoded_n);
        if(!enc||!(encoded=malloc(encoded_n+1U))){
            code=500;detail="internal server error";goto done;
        }
        memcpy(encoded,enc,encoded_n);encoded[encoded_n]=0;
    }
    if(!catalog_alive(cancel))goto interrupted;
    goto done;
interrupted:
    code=503;detail="remote model catalog interrupted or busy";
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    (void)pthread_mutex_unlock(lane);
    if(code==200&&encoded) {
        if(catalog_alive(cancel)){
            code=fetch_catalog(&target,encoded,encoded_n,cancel,response,error);detail=NULL;
        }else{code=503;detail="remote model catalog interrupted or busy";}
    }
    if(encoded){vr_crypto_clear(encoded,encoded_n);free(encoded);}
    free(target.url);
    return detail?reply(response,code,detail):code;
}

/* Dormant diagnostics: share B85's exact destination parser, all-address
 * resolver, opensocket pinning and curl callbacks; GET code above retains
 * its existing URL suffix, token decode and response semantics. */
void vr_subtitle_diagnostic_result_clear(vr_subtitle_diagnostic_result *out) {
    if(!out)return;
    yyjson_doc_free(out->model.envelope);
    if(out->raw){vr_crypto_clear(out->raw,out->raw_capacity);free(out->raw);}
    memset(out,0,sizeof(*out));
}
static bool diagnostic_post(const char *url,const char *token,size_t token_n,
    const char *payload,size_t payload_n,const char *user_agent,uint64_t timeout_ms,
    size_t max_bytes,bool chat,bool raw_wire,bool multipart,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *e) {
    if(!out)return false;
    memset(out,0,sizeof(*out));out->model.outcome=VR_MODEL_LOCAL_ERROR;
#if !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)url;(void)token;(void)token_n;(void)payload;(void)payload_n;(void)user_agent;
    (void)timeout_ms;(void)max_bytes;(void)chat;(void)raw_wire;(void)multipart;(void)cancel;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"subtitle provider execution is not qualified");
    return false;
#else
    /* This macro is intentionally not enabled by any repository target.
     * No arbitrary caller-selected agent/header, proxies, redirects or test
     * loopback reuse. Request-derived URLs must undergo admission separately. */
    if(!url||strlen(url)>BASE_MAX||!raw_clean(url,strlen(url))||
       !payload||!payload_n||payload_n>256U*1024U||!max_bytes||max_bytes>CATALOG_FRAME_MAX||
       timeout_ms<1000U||timeout_ms>600000U||(token_n&&!token)||token_n>8192U||
       (user_agent&&strcmp(user_agent,"Index-Translate-Client/1.0"))||
       (multipart&&!raw_wire)||(raw_wire&&(chat||user_agent))) {
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle diagnostic transport arguments");return false;
    }
    if(!catalog_alive(cancel)){out->model.outcome=VR_MODEL_CANCELED;return false;}
    for(size_t i=0;i<token_n;++i){
        unsigned char ch=(unsigned char)token[i];
        if(ch<0x20U||ch>=0x7fU){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid diagnostic authorization token");return false;
        }
    }
    catalog_target target={0};const char *detail=NULL;
    int64_t started=catalog_now_ms();
    if(started<0)return false;
    if(endpoint_raw(url,false,&target,&detail)!=200||target.mock){
        free(target.url);vr_error_set(e,VR_ERROR_UNAVAILABLE,"subtitle diagnostic destination held");return false;
    }
    bool finished=false;char *header=NULL;
    CURL *curl=NULL;struct curl_slist *headers=NULL,*resolved=NULL,*next=NULL;
    body b={.limit=max_bytes,.cancel=cancel};
    if(!target.literal){
        if(!vr_catalog_dns_resolve(target.host,target.port,cancel,&target.addresses)||
           target.addresses.result!=VR_CATALOG_DNS_OK)goto done;
    }
    if(!target.addresses.count||target.addresses.count>VR_CATALOG_DNS_MAX)goto done;
    for(uint32_t i=0;i<target.addresses.count;++i)
        if(!vr_catalog_public(&target.addresses.addresses[i]))goto done;
    if(!catalog_alive(cancel)){out->model.outcome=VR_MODEL_CANCELED;goto done;}
    int64_t now=catalog_now_ms();
    if(now<started||(uint64_t)(now-started)>=timeout_ms){out->timeout=true;goto done;}
    long remaining=(long)(timeout_ms-(uint64_t)(now-started));
    if(!vr_curl_runtime_init(e))goto done;
    b.data=malloc(max_bytes);curl=curl_easy_init();
    if(!b.data||!curl)goto done;
    headers=curl_slist_append(NULL,multipart?
        "Content-Type: multipart/form-data; boundary=" VR_ASR_WIRE_BOUNDARY:
        "Content-Type: application/json");
    if(!headers)goto done;
    if(token_n){
        header=malloc(token_n+23U);if(!header)goto done;
        memcpy(header,"Authorization: Bearer ",22U);
        memcpy(header+22U,token,token_n);header[22U+token_n]=0;
        next=curl_slist_append(headers,header);if(!next)goto done;headers=next;
    }
#define DIAG_OPT(k,v) do { if(curl_easy_setopt(curl,k,v)!=CURLE_OK)goto done; } while(0)
    if(!target.literal){resolved=resolve_list(&target);if(!resolved)goto done;}
    DIAG_OPT(CURLOPT_URL,target.url);
    DIAG_OPT(CURLOPT_PROTOCOLS_STR,"https");DIAG_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    DIAG_OPT(CURLOPT_FOLLOWLOCATION,0L);DIAG_OPT(CURLOPT_PROXY,"");DIAG_OPT(CURLOPT_NOPROXY,"*");
    DIAG_OPT(CURLOPT_SSL_VERIFYPEER,1L);DIAG_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    DIAG_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);DIAG_OPT(CURLOPT_FRESH_CONNECT,1L);
    DIAG_OPT(CURLOPT_RESOLVE,resolved);DIAG_OPT(CURLOPT_OPENSOCKETFUNCTION,opensocket);
    DIAG_OPT(CURLOPT_OPENSOCKETDATA,&target);
    DIAG_OPT(CURLOPT_NOSIGNAL,1L);DIAG_OPT(CURLOPT_POST,1L);
    DIAG_OPT(CURLOPT_POSTFIELDS,payload);DIAG_OPT(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)payload_n);
    DIAG_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining);DIAG_OPT(CURLOPT_TIMEOUT_MS,remaining);
    DIAG_OPT(CURLOPT_HTTPHEADER,headers);
    if(user_agent)DIAG_OPT(CURLOPT_USERAGENT,user_agent);
    DIAG_OPT(CURLOPT_WRITEFUNCTION,receive);DIAG_OPT(CURLOPT_WRITEDATA,&b);
    DIAG_OPT(CURLOPT_NOPROGRESS,0L);DIAG_OPT(CURLOPT_XFERINFOFUNCTION,progress);DIAG_OPT(CURLOPT_XFERINFODATA,&b);
    DIAG_OPT(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)max_bytes);
#undef DIAG_OPT
    if(!catalog_alive(cancel)){out->model.outcome=VR_MODEL_CANCELED;goto done;}
    out->attempted=true;
    CURLcode rc=curl_easy_perform(curl);
    long status=0;curl_off_t declared=-1;
    (void)curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    (void)curl_easy_getinfo(curl,CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,&declared);
    out->model.status=status;out->timeout=rc==CURLE_OPERATION_TIMEDOUT;
    if(!catalog_alive(cancel))out->model.outcome=VR_MODEL_CANCELED;
    else if(status&&(status<200||status>=300)){
        out->model.outcome=VR_MODEL_HTTP_ERROR;
        if(chat&&status==400&&rc==CURLE_OK&&!b.overflow&&b.n<=16384U)
            out->model.rejection=vr_model_rejected_field(b.data,b.n);
    }else if(b.overflow||rc==CURLE_FILESIZE_EXCEEDED||(declared>=0&&(uint64_t)declared>max_bytes)){
        out->model.outcome=VR_MODEL_OVERSIZED;
        out->model.oversized_declared=rc==CURLE_FILESIZE_EXCEEDED||(declared>=0&&(uint64_t)declared>max_bytes);
    }else if(rc!=CURLE_OK||!status)out->model.outcome=status?VR_MODEL_READ_ERROR:VR_MODEL_TRANSPORT_ERROR;
    else if(raw_wire)out->model.outcome=VR_MODEL_SUCCESS;
    else {
        char *ct=NULL;bool sse=false;
        (void)curl_easy_getinfo(curl,CURLINFO_CONTENT_TYPE,&ct);
        if(chat&&ct)for(const char *p=ct;*p;++p)
            if(!strncasecmp(p,"text/event-stream",17U)){sse=true;break;}
        if(vr_model_decode_chat(b.data,b.n,sse,max_bytes,&out->model.envelope,e))
            out->model.outcome=VR_MODEL_SUCCESS;
        else out->model.outcome=e&&e->code==VR_ERROR_OUT_OF_MEMORY?VR_MODEL_LOCAL_ERROR:VR_MODEL_INVALID_JSON;
    }
    if(raw_wire&&rc==CURLE_OK&&!b.overflow&&
       (out->model.outcome==VR_MODEL_SUCCESS||out->model.outcome==VR_MODEL_HTTP_ERROR)){
        out->raw=b.data;out->raw_length=b.n;out->raw_capacity=max_bytes;out->raw_complete=true;b.data=NULL;
    }
    finished=true;
done:
    now=catalog_now_ms();
    if(now>=started)out->model.elapsed_ms=(uint64_t)(now-started);
    if(curl)curl_easy_cleanup(curl);
    curl_slist_free_all(resolved);
    if(headers){for(struct curl_slist *h=headers;h;h=h->next)vr_crypto_clear(h->data,strlen(h->data));curl_slist_free_all(headers);}
    if(header){vr_crypto_clear(header,token_n+23U);free(header);}
    if(b.data){vr_crypto_clear(b.data,max_bytes);free(b.data);}
    free(target.url);
    if(!finished&&out->model.outcome!=VR_MODEL_CANCELED)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"subtitle diagnostic destination or setup held");
    return finished;
#endif
}

bool vr_subtitle_diagnostic_https_post(const char *url,const char *token,size_t token_n,
    const char *payload,size_t payload_n,const char *user_agent,uint64_t timeout_ms,
    size_t max_bytes,bool chat,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *e){
    return diagnostic_post(url,token,token_n,payload,payload_n,user_agent,timeout_ms,max_bytes,
        chat,false,false,cancel,out,e);
}
bool vr_subtitle_diagnostic_asr_post(const char *url,const char *token,size_t token_n,
    const char *payload,size_t payload_n,bool multipart,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *e){
#if !defined(VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)url;(void)token;(void)token_n;(void)payload;(void)payload_n;(void)multipart;(void)cancel;
    if(out){memset(out,0,sizeof(*out));out->model.outcome=VR_MODEL_LOCAL_ERROR;}
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"ASR diagnostic wire execution is not qualified");return false;
#else
    return diagnostic_post(url,token,token_n,payload,payload_n,NULL,30000U,2U*1024U*1024U,
        false,true,multipart,cancel,out,e);
#endif
}

/* B112 source-only HF probe/manifest GET. Uses B85 validated direct public
 * address pinning and never sends an arbitrary proxy or follows redirects. */
void vr_hf_result_clear(vr_hf_result *r){
    if(!r)return;
    if(r->body){vr_crypto_clear(r->body,r->body_capacity);free(r->body);}
    memset(r,0,sizeof(*r));
}
#if defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
typedef struct {size_t bytes;long status;bool final,body_seen,bad;const atomic_bool *cancel;} hf_headers;
static bool hf_host(const char *host,bool manifest){
    size_t n=strlen(host);while(n&&host[n-1U]=='.')--n;
    static const char suffix[]="huggingface.co";
    size_t len=sizeof(suffix)-1U;
    if(n<len||strncasecmp(host+n-len,suffix,len))return false;
    if(n==len)return !manifest||!strcmp(host,suffix);
    return !manifest&&host[n-len-1U]=='.';
}
/* Real GET (NOT HEAD / Range). Stop curl in final header callback before
 * body transfer; deliberate CURLE_WRITE_ERROR is success only with exact
 * final status proof and no invoked body callback. */
static size_t hf_probe_header(char *p,size_t size,size_t count,void *arg){
    hf_headers *h=arg;
    if(size&&count>SIZE_MAX/size){h->bad=true;return 0;}
    size_t n=size*count;
    if(!catalog_alive(h->cancel)||n>131072U-h->bytes){h->bad=true;return 0;}
    h->bytes+=n;
    if(n>=5U&&!memcmp(p,"HTTP/",5U)){
        if(n<13U||(memcmp(p,"HTTP/1.1 ",9U)&&memcmp(p,"HTTP/1.0 ",9U))||
           p[9]<'1'||p[9]>'5'||p[10]<'0'||p[10]>'9'||p[11]<'0'||p[11]>'9'||
           (p[12]!=' '&&p[12]!='\r'&&p[12]!='\n')){
            h->bad=true;return 0;
        }
        h->status=(long)(p[9]-'0')*100L+(long)(p[10]-'0')*10L+(long)(p[11]-'0');
    }else if(n==2U&&p[0]=='\r'&&p[1]=='\n'){
        if(h->status>=200L){h->final=true;return 0;}
        if(h->status<100L||h->status==101L){h->bad=true;return 0;}
        h->status=0;
    }
    return n;
}
static size_t hf_no_body(char *p,size_t size,size_t count,void *arg){
    (void)p;(void)size;(void)count;
    hf_headers *h=arg;h->body_seen=true;return 0;
}
static bool hf_get(const char *url,const char *token,size_t token_n,bool manifest,
    const atomic_bool *cancel,vr_hf_result *out,vr_error *e){
    if(!out||!e)return false;
    memset(out,0,sizeof(*out));
    if(!url||strlen(url)>(manifest?16384U:BASE_MAX)||!raw_clean(url,strlen(url))||
       (!manifest&&token_n)||token_n>8192U||(token_n&&!token)||!catalog_alive(cancel))
        goto held_early;
    for(size_t i=0;i<token_n;++i){unsigned char c=(unsigned char)token[i];if(c<0x20U||c>=0x7fU)goto held_early;}
    catalog_target target={0};const char *detail=NULL;int64_t start=catalog_now_ms();
    if(start<0)return false;
    bool finished=false;CURL *curl=NULL;struct curl_slist *resolved=NULL,*headers=NULL;
    char *authorization=NULL;body b={.limit=CATALOG_FRAME_MAX,.cancel=cancel};
    hf_headers hdr={.cancel=cancel};
    if(endpoint_raw(url,false,&target,&detail)!=200||target.mock||!hf_host(target.host,manifest))goto done;
    if(manifest){
        /* Token may only be used for the exact HF API revision manifest
         * route on canonical official host; no token to subdomains/CDN. */
        static const char pre[]="https://huggingface.co/api/models/";
        const char *last=strrchr(url,'/');
        if(strncmp(url,pre,sizeof(pre)-1U)||strcmp(url,target.url)||!last||!last[1]||
           last-url<(ptrdiff_t)(sizeof(pre)+9U)||memcmp(last-9U,"/revision",9U))goto done;
    }
    if(!target.literal){
        if(!vr_catalog_dns_resolve(target.host,target.port,cancel,&target.addresses)||
           target.addresses.result!=VR_CATALOG_DNS_OK)goto done;
    }
    if(!target.addresses.count||target.addresses.count>VR_CATALOG_DNS_MAX)goto done;
    for(uint32_t i=0;i<target.addresses.count;++i)
        if(!vr_catalog_public(&target.addresses.addresses[i]))goto done;
    int64_t now=catalog_now_ms();uint64_t timeout=manifest?600000U:20000U;
    if(now<start||(uint64_t)(now-start)>=timeout||!catalog_alive(cancel))goto done;
    long remaining=(long)(timeout-(uint64_t)(now-start));
    if(!vr_curl_runtime_init(e))goto done;
    curl=curl_easy_init();if(!curl)goto done;
    if(!target.literal){resolved=resolve_list(&target);if(!resolved)goto done;}
    if(token_n){
        authorization=malloc(token_n+23U);if(!authorization)goto done;
        memcpy(authorization,"Authorization: Bearer ",22U);memcpy(authorization+22U,token,token_n);authorization[token_n+22U]=0;
        headers=curl_slist_append(NULL,authorization);if(!headers)goto done;
    }
#define HF_OPT(k,v) do {if(curl_easy_setopt(curl,k,v)!=CURLE_OK)goto done;}while(0)
    HF_OPT(CURLOPT_URL,target.url);HF_OPT(CURLOPT_HTTPGET,1L);
    HF_OPT(CURLOPT_PROTOCOLS_STR,"https");HF_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    HF_OPT(CURLOPT_FOLLOWLOCATION,0L);HF_OPT(CURLOPT_PROXY,"");HF_OPT(CURLOPT_NOPROXY,"*");
    HF_OPT(CURLOPT_SSL_VERIFYPEER,1L);HF_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    HF_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);HF_OPT(CURLOPT_FRESH_CONNECT,1L);
    HF_OPT(CURLOPT_RESOLVE,resolved);HF_OPT(CURLOPT_OPENSOCKETFUNCTION,opensocket);HF_OPT(CURLOPT_OPENSOCKETDATA,&target);
    HF_OPT(CURLOPT_NOSIGNAL,1L);HF_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining);HF_OPT(CURLOPT_TIMEOUT_MS,remaining);
    HF_OPT(CURLOPT_HTTPHEADER,headers);
    HF_OPT(CURLOPT_NOPROGRESS,0L);HF_OPT(CURLOPT_XFERINFOFUNCTION,progress);HF_OPT(CURLOPT_XFERINFODATA,&b);
    if(manifest){
        b.data=malloc(CATALOG_FRAME_MAX);if(!b.data)goto done;
        HF_OPT(CURLOPT_WRITEFUNCTION,receive);HF_OPT(CURLOPT_WRITEDATA,&b);
        HF_OPT(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)CATALOG_FRAME_MAX);
    }else{
        HF_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
        HF_OPT(CURLOPT_HEADERFUNCTION,hf_probe_header);HF_OPT(CURLOPT_HEADERDATA,&hdr);
        HF_OPT(CURLOPT_WRITEFUNCTION,hf_no_body);HF_OPT(CURLOPT_WRITEDATA,&hdr);
    }
#undef HF_OPT
    if(!catalog_alive(cancel))goto done;
    out->attempted=true;
    CURLcode rc=curl_easy_perform(curl);long status=0;
    (void)curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    if(!catalog_alive(cancel))goto done;
    if(manifest){
        out->has_status=status>=200L&&status<=599L;out->status=out->has_status?status:0;
        if(rc==CURLE_OK&&out->has_status&&status<300L&&!b.overflow){
            out->body=b.data;out->body_length=b.n;out->body_capacity=CATALOG_FRAME_MAX;out->body_complete=true;b.data=NULL;
        }
        finished=true;
    }else if(rc==CURLE_WRITE_ERROR&&hdr.final&&!hdr.bad&&!hdr.body_seen&&status==hdr.status){
        out->has_status=true;out->status=status;out->headers_complete=true;finished=true;
    }else if(!hdr.bad&&!hdr.body_seen&&!hdr.final&&rc!=CURLE_OK){
        /* Actual transport failure only; never infer a status from a partial
         * header or leave a half-complete exchange counted as success. */
        finished=true;
    }
done:
    now=catalog_now_ms();if(now>=start)out->elapsed_ms=(uint64_t)(now-start);
    if(curl)curl_easy_cleanup(curl);curl_slist_free_all(resolved);
    if(headers){for(struct curl_slist *h=headers;h;h=h->next)vr_crypto_clear(h->data,strlen(h->data));curl_slist_free_all(headers);}
    if(authorization){vr_crypto_clear(authorization,token_n+23U);free(authorization);}
    if(b.data){vr_crypto_clear(b.data,CATALOG_FRAME_MAX);free(b.data);}
    free(target.url);
    if(!finished)vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF destination or transport qualification held");
    return finished;
held_early:
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF probe or manifest arguments held");return false;
}
#endif
bool vr_hf_probe_get(const char *url,const atomic_bool *cancel,vr_hf_result *out,vr_error *e){
#if defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    return hf_get(url,NULL,0,false,cancel,out,e);
#else
    (void)url;(void)cancel;if(out)memset(out,0,sizeof(*out));vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF transport not qualified");return false;
#endif
}
bool vr_hf_manifest_get(const char *url,const char *token,size_t token_n,const atomic_bool *cancel,vr_hf_result *out,vr_error *e){
#if defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    return hf_get(url,token,token_n,true,cancel,out,e);
#else
    (void)url;(void)token;(void)token_n;(void)cancel;if(out)memset(out,0,sizeof(*out));vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF transport not qualified");return false;
#endif
}

/* B147 actual multi-handle pull stream. Same public-address DNS and socket
 * pinning primitives as B85/B92/B112 above. No normal target enables it. */
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include "videoroll/whisper_snapshot_control.h"
#define HF_STREAM_URL_MAX 16384U
#define HF_STREAM_BUF (64U*1024U)
#define HF_STREAM_HEADER_MAX (128U*1024U)
#define HF_STREAM_BYTES_MAX UINT64_C(549755813888)
#define HF_STREAM_REDIRECT_MAX 10U
struct vr_hf_blob_stream {
    catalog_target target;
    CURL *easy;CURLM *multi;
    struct curl_slist *resolved,*headers;
    bool added,poisoned,paused,finished,bad,body_seen,header_final,location_seen,
        length_seen,transfer_seen,encoding_seen;
    CURLcode outcome;
    long status;
    uint64_t limit,received,length;
    int64_t deadline;
    const atomic_bool *cancel;
    size_t header_bytes,head,tail;
    char location[HF_STREAM_URL_MAX+1U];
    unsigned char buffer[HF_STREAM_BUF];
};
static bool hf_stream_live(int64_t deadline,const atomic_bool *cancel){
    int64_t now=catalog_now_ms();return now>=0&&now<deadline&&catalog_alive(cancel);
}
static bool hf_stream_gate(const vr_whisper_snapshot_plan *plan,bool owner,bool bound,const char *token,size_t token_n){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!plan||!owner||!v||(strcmp(v,"true")&&strcmp(v,"1"))||token_n>8192U||
       (token_n&&(!token||!bound)))return false;
    if(vr_snapshot_plan_is_embedding(plan)){
#if !defined(VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT) || VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT != 1
        return false;
#endif
    }
    for(size_t i=0;i<token_n;++i){
        unsigned char c=(unsigned char)token[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
            c=='-'||c=='_'||c=='.'||c=='~'||c=='+'||c=='/'||c=='='))return false;
    }
    return true;
}
static bool hf_digit_hex(unsigned char c,unsigned *n){
    if(c>='0'&&c<='9')*n=(unsigned)(c-'0');
    else if(c>='A'&&c<='F')*n=(unsigned)(c-'A'+10);
    else if(c>='a'&&c<='f')*n=(unsigned)(c-'a'+10);
    else return false;
    return true;
}
static bool hf_url_bytes(const char *p,size_t n){
    if(!p||!n||n>HF_STREAM_URL_MAX||!raw_clean(p,n)||memchr(p,'#',n))return false;
    for(size_t i=0;i<n;++i){
        if(p[i]!='%')continue;
        unsigned a,b;
        if(i+2U>=n||!hf_digit_hex((unsigned char)p[i+1U],&a)||!hf_digit_hex((unsigned char)p[i+2U],&b))return false;
        unsigned ch=(a<<4U)|b;
        if(ch<=31U||ch==127U||ch=='\\')return false;
        i+=2U;
    }
    return true;
}
static bool hf_exact_host(const char *host,size_t n,const char *name){return strlen(name)==n&&!memcmp(host,name,n);}
static bool hf_cdn(const char *h,size_t n){
    static const char *const allowed[]={"cdn-lfs.huggingface.co","cdn-lfs.hf.co",
        "cdn-lfs-us-1.hf.co","cdn-lfs-eu-1.hf.co","cas-bridge.xethub.hf.co"};
    for(size_t i=0;i<sizeof(allowed)/sizeof(*allowed);++i)if(hf_exact_host(h,n,allowed[i]))return true;
    return false;
}
/* Only canonical literal https:// host authority with default port.
 * CDN signed query permitted only after redirect from verified hop.
 * Same-origin redirect only exact cache prefix, no query/fragment.
 * Reject absolute-path dot segments rather than letting URL parser
 * normalize an aliased destination, including encoded dot components. */
static bool hf_path_sane(const char *p){
    size_t n=strcspn(p,"?");if(!n||p[0]!='/')return false;
    size_t at=1U;
    for(size_t i=1U;i<=n;++i){
        if(i<n&&p[i]!='/')continue;
        size_t len=i-at;if(!len)return false;
        unsigned dots=0;bool only=true;
        for(size_t j=at;j<i;){
            if(p[j]=='.'){++dots;++j;continue;}
            if(p[j]=='%'&&j+2U<i&&p[j+1U]=='2'&&(p[j+2U]=='e'||p[j+2U]=='E')){++dots;j+=3U;continue;}
            only=false;break;
        }
        if(only&&(dots==1U||dots==2U))return false;
        at=i+1U;
    }
    return true;
}
static bool hf_stream_target(const char *url,bool initial,bool left_origin,catalog_target *t,bool *official){
    memset(t,0,sizeof(*t));*official=false;
    static const char scheme[]="https://",cache[]="/api/resolve-cache/models/";
    size_t n=strnlen(url,HF_STREAM_URL_MAX+1U);
    if(!hf_url_bytes(url,n)||strncmp(url,scheme,sizeof(scheme)-1U))return false;
    const char *host=url+sizeof(scheme)-1U,*p=strchr(host,'/');
    if(!p||!hf_path_sane(p))return false;
    size_t h=(size_t)(p-host);
    *official=hf_exact_host(host,h,"huggingface.co");
    if(*official){
        if(left_origin||strchr(p,'?'))return false;
        if(!initial&&strncmp(p,cache,sizeof(cache)-1U))return false;
    }else if(initial||!hf_cdn(host,h))return false;
    if(!h||h>=sizeof(t->host))return false;
    memcpy(t->host,host,h);t->host[h]=0;t->port=443U;
    t->url=strdup(url);return t->url!=NULL;
}
static bool hf_redirect_status(long s){return s==301L||s==302L||s==303L||s==307L||s==308L;}
static bool hf_header_key(const char *p,size_t n,const char *s){return strlen(s)==n&&!strncasecmp(p,s,n);}
static bool hf_decimal(const char *p,size_t n,uint64_t *out){
    if(!n||n>20U)return false;
    uint64_t x=0;
    for(size_t i=0;i<n;++i){if(p[i]<'0'||p[i]>'9')return false;
        unsigned d=(unsigned)(p[i]-'0');if(x>(UINT64_MAX-d)/10U)return false;x=x*10U+d;}
    *out=x;return true;
}
static size_t hf_stream_header(char *p,size_t size,size_t count,void *arg){
    vr_hf_blob_stream *s=arg;
    if(size&&count>SIZE_MAX/size){s->bad=true;return 0;}
    size_t n=size*count;
    if(!hf_stream_live(s->deadline,s->cancel)||s->header_final||
       n>HF_STREAM_HEADER_MAX-s->header_bytes||n<2U||p[n-2U]!='\r'||p[n-1U]!='\n'){
        s->bad=true;return 0;
    }
    s->header_bytes+=n;
    if(!s->status){
        if(n<14U||(memcmp(p,"HTTP/1.1 ",9U)&&memcmp(p,"HTTP/1.0 ",9U))||
           p[9]<'2'||p[9]>'5'||p[10]<'0'||p[10]>'9'||p[11]<'0'||p[11]>'9'||
           (p[12]!=' '&&p[12]!='\r')){s->bad=true;return 0;}
        for(size_t i=12U;i<n-2U;++i)if((unsigned char)p[i]<32U||(unsigned char)p[i]==127U){s->bad=true;return 0;}
        s->status=100L*(p[9]-'0')+10L*(p[10]-'0')+(p[11]-'0');return n;
    }
    if(n==2U){
        if((s->length_seen&&s->transfer_seen)||
           (s->status==200L&&(!s->length_seen&&!s->transfer_seen))||
           (s->status==200L&&(s->location_seen||(s->length_seen&&s->length>s->limit)))||
           (hf_redirect_status(s->status)&&!s->location_seen)){
            s->bad=true;return 0;
        }
        s->header_final=true;
        /* Abort before consuming redirect/error body; expected WRITE_ERROR
         * checked against exact completed response code, no body seen. */
        return s->status==200L?n:0U;
    }
    const char *colon=memchr(p,':',n-2U);
    if(!colon||colon==p){s->bad=true;return 0;}
    size_t key=(size_t)(colon-p);
    for(size_t i=0;i<key;++i){
        unsigned char c=(unsigned char)p[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_')){s->bad=true;return 0;}
    }
    const char *v=colon+1,*end=p+n-2U;
    while(v<end&&(*v==' '||*v=='\t'))++v;
    while(end>v&&(end[-1]==' '||end[-1]=='\t'))--end;
    size_t len=(size_t)(end-v);
    for(size_t i=0;i<len;++i)if((unsigned char)v[i]<32U&&(v[i]!='\t')){s->bad=true;return 0;}
    if(hf_header_key(p,key,"Location")){
        if(s->location_seen||!hf_url_bytes(v,len)){s->bad=true;return 0;}
        memcpy(s->location,v,len);s->location[len]=0;s->location_seen=true;
    }else if(hf_header_key(p,key,"Content-Length")){
        if(s->length_seen||!hf_decimal(v,len,&s->length)){s->bad=true;return 0;}
        s->length_seen=true;
    }else if(hf_header_key(p,key,"Transfer-Encoding")){
        if(s->transfer_seen||len!=7U||strncasecmp(v,"chunked",7U)){s->bad=true;return 0;}
        s->transfer_seen=true;
    }else if(hf_header_key(p,key,"Content-Encoding")){
        if(s->encoding_seen||len!=8U||strncasecmp(v,"identity",8U)){s->bad=true;return 0;}
        s->encoding_seen=true;
    }else if(hf_header_key(p,key,"Content-Range")){s->bad=true;return 0;}
    return n;
}
static size_t hf_stream_body(char *p,size_t size,size_t count,void *arg){
    vr_hf_blob_stream *s=arg;
    if(size&&count>SIZE_MAX/size){s->bad=true;return 0;}
    size_t n=size*count;s->body_seen=true;
    if(s->bad||!s->header_final||s->status!=200L||!hf_stream_live(s->deadline,s->cancel)||
       n>HF_STREAM_BUF||(uint64_t)n>s->limit-s->received||
       (s->length_seen&&(uint64_t)n>s->length-s->received)){s->bad=true;return 0;}
    if(n>HF_STREAM_BUF-s->tail){s->paused=true;return CURL_WRITEFUNC_PAUSE;}
    memcpy(s->buffer+s->tail,p,n);s->tail+=n;s->received+=(uint64_t)n;return n;
}
static int hf_stream_progress(void *arg,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;vr_hf_blob_stream *s=arg;
    return !hf_stream_live(s->deadline,s->cancel);
}
static void hf_wipe_free(char **s){if(*s){vr_crypto_clear(*s,strlen(*s));free(*s);*s=NULL;}}
static bool hf_stop_hop(vr_hf_blob_stream *s){
    if(s->poisoned)return false;
    if(s->added&&curl_multi_remove_handle(s->multi,s->easy)!=CURLM_OK){s->poisoned=true;return false;}
    s->added=false;
    if(s->easy){curl_easy_cleanup(s->easy);s->easy=NULL;}
    if(s->multi){
        if(curl_multi_cleanup(s->multi)!=CURLM_OK){s->poisoned=true;return false;}
        s->multi=NULL;
    }
    curl_slist_free_all(s->resolved);s->resolved=NULL;
    if(s->headers){
        for(struct curl_slist *h=s->headers;h;h=h->next)vr_crypto_clear(h->data,strlen(h->data));
        curl_slist_free_all(s->headers);s->headers=NULL;
    }
    hf_wipe_free(&s->target.url);vr_crypto_clear(s->location,sizeof(s->location));
    vr_crypto_clear(s->buffer,sizeof(s->buffer));return true;
}
static bool hf_start_hop(vr_hf_blob_stream *s,const char *url,bool initial,bool left,
    const char *token,size_t token_n,bool *official,vr_error *e){
    if(!hf_stream_target(url,initial,left,&s->target,official)||!hf_stream_live(s->deadline,s->cancel))return false;
    int64_t now=catalog_now_ms();
    if(now<0||s->deadline-now<5000||!vr_catalog_dns_resolve(s->target.host,443U,s->cancel,&s->target.addresses)||
       s->target.addresses.result!=VR_CATALOG_DNS_OK||!s->target.addresses.count||
       s->target.addresses.count>VR_CATALOG_DNS_MAX||!hf_stream_live(s->deadline,s->cancel))return false;
    for(uint32_t i=0;i<s->target.addresses.count;++i)
        if(!vr_catalog_public(&s->target.addresses.addresses[i]))return false;
    if(!vr_curl_runtime_init(e))return false;
    s->resolved=resolve_list(&s->target);s->easy=curl_easy_init();s->multi=curl_multi_init();
    if(!s->resolved||!s->easy||!s->multi)return false;
    if(*official&&!left&&token_n){
        char *auth=malloc(token_n+23U);if(!auth)return false;
        memcpy(auth,"Authorization: Bearer ",22U);memcpy(auth+22U,token,token_n);auth[token_n+22U]=0;
        s->headers=curl_slist_append(NULL,auth);vr_crypto_clear(auth,token_n+23U);free(auth);
        if(!s->headers)return false;
    }
    now=catalog_now_ms();if(now<0||now>=s->deadline)return false;
    long remaining=(long)(s->deadline-now);
#define STREAM_OPT(k,v) do {if(curl_easy_setopt(s->easy,k,v)!=CURLE_OK)return false;}while(0)
    STREAM_OPT(CURLOPT_URL,s->target.url);STREAM_OPT(CURLOPT_HTTPGET,1L);
    STREAM_OPT(CURLOPT_PROTOCOLS_STR,"https");STREAM_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    STREAM_OPT(CURLOPT_FOLLOWLOCATION,0L);STREAM_OPT(CURLOPT_PROXY,"");STREAM_OPT(CURLOPT_NOPROXY,"*");
    STREAM_OPT(CURLOPT_SSL_VERIFYPEER,1L);STREAM_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    STREAM_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);STREAM_OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);
    STREAM_OPT(CURLOPT_FRESH_CONNECT,1L);STREAM_OPT(CURLOPT_FORBID_REUSE,1L);
    STREAM_OPT(CURLOPT_PATH_AS_IS,1L);STREAM_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    STREAM_OPT(CURLOPT_HTTP_CONTENT_DECODING,0L);STREAM_OPT(CURLOPT_BUFFERSIZE,16384L);
    STREAM_OPT(CURLOPT_RESOLVE,s->resolved);STREAM_OPT(CURLOPT_OPENSOCKETFUNCTION,opensocket);
    STREAM_OPT(CURLOPT_OPENSOCKETDATA,&s->target);
    STREAM_OPT(CURLOPT_NOSIGNAL,1L);STREAM_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining>10000L?10000L:remaining);
    STREAM_OPT(CURLOPT_TIMEOUT_MS,remaining);STREAM_OPT(CURLOPT_HTTPHEADER,s->headers);
    STREAM_OPT(CURLOPT_HEADERFUNCTION,hf_stream_header);STREAM_OPT(CURLOPT_HEADERDATA,s);
    STREAM_OPT(CURLOPT_WRITEFUNCTION,hf_stream_body);STREAM_OPT(CURLOPT_WRITEDATA,s);
    STREAM_OPT(CURLOPT_NOPROGRESS,0L);STREAM_OPT(CURLOPT_XFERINFOFUNCTION,hf_stream_progress);
    STREAM_OPT(CURLOPT_XFERINFODATA,s);STREAM_OPT(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)s->limit);
#undef STREAM_OPT
    if(curl_multi_add_handle(s->multi,s->easy)!=CURLM_OK){s->poisoned=true;return false;}
    s->added=true;return true;
}
static bool hf_pump(vr_hf_blob_stream *s,bool headers){
    while(hf_stream_live(s->deadline,s->cancel)&&!s->bad&&!s->poisoned){
        int running=0;
        if(curl_multi_perform(s->multi,&running)!=CURLM_OK){s->bad=true;return false;}
        int pending=0;CURLMsg *msg;
        while((msg=curl_multi_info_read(s->multi,&pending))!=NULL){
            if(msg->msg!=CURLMSG_DONE||msg->easy_handle!=s->easy||s->finished){s->bad=true;return false;}
            s->finished=true;s->outcome=msg->data.result;
        }
        if(s->bad)return false;
        if(s->finished||s->tail>s->head||(headers&&s->header_final))return true;
        if(!running||s->paused){s->bad=true;return false;}
        int fds=0;if(curl_multi_poll(s->multi,NULL,0,50,&fds)!=CURLM_OK){s->bad=true;return false;}
    }
    return false;
}
static bool hf_status_exact(vr_hf_blob_stream *s){
    long code=0;return s->header_final&&!s->bad&&curl_easy_getinfo(s->easy,CURLINFO_RESPONSE_CODE,&code)==CURLE_OK&&code==s->status;
}
static char *hf_next_url(vr_hf_blob_stream *s,bool official){
    static const char origin[]="https://huggingface.co",prefix[]="/api/resolve-cache/models/";
    if(s->location[0]=='/'){
        if(!official||strncmp(s->location,prefix,sizeof(prefix)-1U))return NULL;
        size_t n=strlen(s->location);
        if(n>HF_STREAM_URL_MAX-(sizeof(origin)-1U))return NULL;
        char *url=malloc(sizeof(origin)+n);if(!url)return NULL;
        memcpy(url,origin,sizeof(origin)-1U);memcpy(url+sizeof(origin)-1U,s->location,n+1U);return url;
    }
    return strdup(s->location);
}
static void hf_reset_hop(vr_hf_blob_stream *s){
    s->paused=s->finished=s->bad=s->body_seen=s->header_final=s->location_seen=false;
    s->length_seen=s->transfer_seen=s->encoding_seen=false;
    s->status=0;s->received=s->length=0;s->header_bytes=s->head=s->tail=0;
}
#endif
bool vr_hf_manifest_get_plan(const struct vr_whisper_snapshot_plan *plan,bool owner,bool bound,
    const char *token,size_t n,int64_t deadline,const atomic_bool *cancel,vr_hf_result *out,vr_error *e){
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    int64_t now=catalog_now_ms();
    /* Existing manifest helper has a 600s fixed bound including DNS.
     * Do not enter if the caller's remaining deadline is shorter. */
    if(out&&e&&now>=0&&deadline>now&&deadline-now>=600000&&hf_stream_gate(plan,owner,bound,token,n)&&
       hf_stream_live(deadline,cancel)){
        bool ok=vr_hf_manifest_get(vr_whisper_snapshot_manifest_url(plan),token,n,cancel,out,e);
        if(hf_stream_live(deadline,cancel))return ok;
        vr_hf_result_clear(out);
    }
#else
    (void)plan;(void)owner;(void)bound;(void)token;(void)n;(void)deadline;(void)cancel;
#endif
    if(out)memset(out,0,sizeof(*out));vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF manifest owner not qualified");return false;
}
bool vr_hf_blob_open(const struct vr_whisper_snapshot_plan *plan,const char *member,size_t member_n,
    bool owner,bool bound,const char *token,size_t token_n,uint64_t limit,int64_t deadline,
    const atomic_bool *cancel,vr_hf_blob_stream **out,vr_error *e){
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!out||*out||!e||limit>HF_STREAM_BYTES_MAX||!hf_stream_gate(plan,owner,bound,token,token_n)||
       !hf_stream_live(deadline,cancel))goto hold;
    int64_t now=catalog_now_ms();if(now<0)goto hold;
    if(deadline>now+600000)deadline=now+600000;
    char *url=NULL;if(!vr_whisper_snapshot_blob_url(plan,member,member_n,&url))goto hold;
    vr_hf_blob_stream *s=calloc(1,sizeof(*s));if(!s){hf_wipe_free(&url);goto hold;}
    s->deadline=deadline;s->cancel=cancel;s->limit=limit;
    bool left=false;
    for(unsigned hop=0;hop<=HF_STREAM_REDIRECT_MAX;++hop){
        bool official=false;
        if(!hf_start_hop(s,url,hop==0U,left,token,token_n,&official,e))break;
        if(!official)left=true; /* irreversible bearer strip */
        hf_wipe_free(&url);
        if(!hf_pump(s,true)||!hf_status_exact(s))break;
        if(s->status==200L){
            if(s->finished&&s->outcome!=CURLE_OK)break;
            *out=s;return true;
        }
        if(!hf_redirect_status(s->status)||!s->finished||s->outcome!=CURLE_WRITE_ERROR||
           s->body_seen||hop==HF_STREAM_REDIRECT_MAX)break;
        url=hf_next_url(s,official);if(!url)break;
        if(!hf_stop_hop(s))break;
        hf_reset_hop(s);
    }
    hf_wipe_free(&url);
    if(hf_stop_hop(s))free(s);else *out=s;
hold:
#else
    (void)plan;(void)member;(void)member_n;(void)owner;(void)bound;(void)token;(void)token_n;
    (void)limit;(void)deadline;(void)cancel;(void)out;
#endif
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF blob stream destination, response or ownership held");return false;
}
bool vr_hf_blob_read(vr_hf_blob_stream *s,unsigned char *buffer,size_t capacity,size_t *n,bool *eof,vr_error *e){
    if(n)*n=0;if(eof)*eof=false;
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!s||!buffer||!capacity||!n||!eof||s->poisoned||s->bad||!hf_stream_live(s->deadline,s->cancel))goto held;
    if(s->head==s->tail){
        s->head=s->tail=0;
        if(s->paused&&!s->finished){
            s->paused=false;
            if(curl_easy_pause(s->easy,CURLPAUSE_CONT)!=CURLE_OK){s->bad=true;goto held;}
        }
        if(!s->finished&&s->head==s->tail&&!hf_pump(s,false))goto held;
    }
    if(s->bad||!hf_status_exact(s)||(s->finished&&s->outcome!=CURLE_OK))goto held;
    if(s->tail>s->head){
        size_t count=s->tail-s->head;if(count>capacity)count=capacity;
        memcpy(buffer,s->buffer+s->head,count);s->head+=count;*n=count;return true;
    }
    if(s->finished&&(!s->length_seen||s->received==s->length)){*eof=true;return true;}
held:
#else
    (void)s;(void)buffer;(void)capacity;
#endif
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF blob stream interrupted or incomplete");return false;
}
bool vr_hf_blob_close(vr_hf_blob_stream **owned,vr_error *e){
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(owned&&*owned&&hf_stop_hop(*owned)){free(*owned);*owned=NULL;return true;}
#else
    (void)owned;
#endif
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"HF stream ownership cleanup unconfirmed");return false;
}

void vr_hf_blob_retain_uncertain(vr_hf_blob_stream *s){
#if defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(s){s->poisoned=true;s->cancel=NULL;}
#else
    (void)s;
#endif
}
