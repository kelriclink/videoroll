/* Included only by publish_review_model_runtime.c under all fixed
 * production trust gates. No exported credential or transport callback. */
#include "videoroll/curl_runtime.h"
#include "videoroll/secret_compat.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct {struct in_addr pin;char resolve[300];} trusted_origin;
static bool trusted_task(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return true;
}
static bool trusted_pin(const char *s,struct in_addr *out){
    if(inet_pton(AF_INET,s,out)!=1)return false;
    uint32_t n=ntohl(out->s_addr);unsigned a=n>>24,b=(n>>16)&255U,c=(n>>8)&255U;
    return a!=0U&&a!=10U&&a!=127U&&a<224U&&
        !(a==100U&&b>=64U&&b<128U)&&!(a==169U&&b==254U)&&
        !(a==172U&&b>=16U&&b<=31U)&&!(a==192U&&b==168U)&&
        !(a==192U&&(b==0U||b==2U||(b==88U&&c==99U)))&&
        !(a==198U&&(b==18U||b==19U||(b==51U&&c==100U)))&&
        !(a==203U&&b==0U&&c==113U);
}
static bool trusted_origin_init(trusted_origin *o){
    static const char base[]=VR_REVIEW_TRUSTED_BASE,endpoint[]=VR_REVIEW_TRUSTED_ENDPOINT;
    static const char scheme[]="https://",chat[]="/chat/completions";
    if(!trusted_pin(VR_REVIEW_TRUSTED_PIN,&o->pin)||strncmp(base,scheme,sizeof(scheme)-1U))return false;
    const char *host=base+sizeof(scheme)-1U,*path=strchr(host,'/');
    if(!path||strcmp(path,"/v1")||strlen(endpoint)!=strlen(base)+sizeof(chat)-1U||
       memcmp(endpoint,base,strlen(base))||strcmp(endpoint+strlen(base),chat)||
       !*VR_REVIEW_TRUSTED_PROVIDER_ID||!*VR_REVIEW_TRUSTED_MODEL_ID)return false;
    size_t n=(size_t)(path-host),label=0;bool dot=false,alpha=false;
    if(!n||n>253U)return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)host[i];
        if(c=='.'){if(!label||host[i-1]=='-')return false;label=0;dot=true;}
        else{
            if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||(c=='-'&&label))||++label>63U)return false;
            if(c>='a'&&c<='z')alpha=true;
        }
    }
    int written=snprintf(o->resolve,sizeof(o->resolve),"%.*s:443:%s",(int)n,host,VR_REVIEW_TRUSTED_PIN);
    return dot&&alpha&&label&&host[n-1]!='-'&&written>0&&(size_t)written<sizeof(o->resolve);
}
static bool trusted_query(vr_db_transaction *tx,const char *sql,int count,const char *const*params,
    vr_db_result **row,vr_error *e){
    vr_db_result_free(*row);*row=NULL;return vr_db_transaction_query(tx,sql,count,params,row,e);
}
static bool trusted_cell(vr_db_result *row,size_t c,const char *expected){
    size_t n=0;const char *s=vr_db_result_value(row,0,c,&n);return s&&n==strlen(expected)&&!memcmp(s,expected,n);
}
/* Only scalar selected fields, exact first selected provider/model, same
 * immutable snapshot. Never send unrelated catalog or raw selected object
 * to application. Credential field appears only after base proof. */
#define TRUSTED_CTE \
    "WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}'::jsonb) v)," \
    " q AS MATERIALIZED (SELECT v,(" QUALIFIED_JSON("v") ") ok FROM raw)," \
    " a AS MATERIALIZED (SELECT ok,CASE WHEN ok AND jsonb_typeof(v->'providers')='array' THEN v->'providers' ELSE '[]'::jsonb END items FROM q)," \
    " e AS (SELECT x.j FROM a CROSS JOIN LATERAL jsonb_array_elements(items) WITH ORDINALITY x(j,ord)" \
    " WHERE jsonb_typeof(x.j->'id')='string' AND x.j->>'id'=$1 ORDER BY x.ord LIMIT 1)," \
    " m AS (SELECT x.j FROM e CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(e.j->'models')='array' THEN e.j->'models' ELSE '[]'::jsonb END)" \
    " WITH ORDINALITY x(j,ord) WHERE jsonb_typeof(x.j->'id')='string' AND x.j->>'id'=$2 ORDER BY x.ord LIMIT 1)"
static int trusted_resolve(vr_db_pool *db,vr_model_provider *provider,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;yyjson_doc *p=NULL,*catalog=NULL;
    char *pid=NULL,*mid=NULL,*cleartext=NULL;size_t clear_n=0;int status=501;
    if(!cancel||!active(cancel))return fail(e,503,"review canceled");
    if(!vr_db_transaction_begin(db,&tx,e)||
       !trusted_query(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",0,NULL,&row,e)||
       !trusted_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&row,e)||
       !trusted_query(tx,"SET LOCAL log_parameter_max_length=0",0,NULL,&row,e)||
       !trusted_query(tx,"SET LOCAL log_parameter_max_length_on_error=0",0,NULL,&row,e))goto done;
    if(!trusted_query(tx,"WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) AS value)"
      " SELECT CASE WHEN " QUALIFIED_JSON("value") " THEN jsonb_build_object('translate_model_provider_id',"
      " CASE WHEN jsonb_typeof(value->'translate_model_provider_id')='string' THEN value->'translate_model_provider_id' END,"
      " 'translate_model_id',CASE WHEN jsonb_typeof(value->'translate_model_id')='string' THEN value->'translate_model_id' END)::text END FROM v",
      0,NULL,&row,e)||vr_db_result_rows(row)!=1U)goto done;
    size_t n=0;const char *raw=vr_db_result_value(row,0,0,&n);
    if(!raw||n>REVIEW_SETTINGS_MAX||!(p=yyjson_read(raw,n,0)))goto done;
    bool valid=true;const char *rp=field(yyjson_doc_get_root(p),"translate_model_provider_id",&valid);
    const char *rm=field(yyjson_doc_get_root(p),"translate_model_id",&valid);
    if(!valid||!vr_model_provider_select(yyjson_doc_get_root(p),rp,rm,&pid,&mid,e))goto done;
    if(strcmp(pid,VR_REVIEW_TRUSTED_PROVIDER_ID)||strcmp(mid,VR_REVIEW_TRUSTED_MODEL_ID)||!strcmp(pid,"index_translate"))goto done;
    const char *ps[]={pid,mid,VR_REVIEW_TRUSTED_BASE,VR_REVIEW_TRUSTED_ENDPOINT};
    if(!trusted_query(tx,TRUSTED_CTE
      " SELECT a.ok, jsonb_array_length(items)<=200, EXISTS(SELECT 1 FROM e), EXISTS(SELECT 1 FROM m),"
      " EXISTS(SELECT 1 FROM e WHERE jsonb_typeof(j->'base_url')='string' AND j->>'base_url' IN ($3,$4)) FROM a",
      4,ps,&row,e)||vr_db_result_rows(row)!=1U)goto done;
    for(size_t i=0;i<5U;++i)if(!trusted_cell(row,i,"t"))goto done;
    if(!active(cancel)){status=503;goto done;}
    if(!trusted_query(tx,TRUSTED_CTE
      " SELECT jsonb_build_object('providers',jsonb_build_array(jsonb_build_object("
      " 'id',e.j->'id','base_url',e.j->'base_url',"
      " 'api_type',CASE WHEN jsonb_typeof(e.j->'api_type')='string' THEN e.j->'api_type' END,"
      " 'api_key_enc',CASE WHEN jsonb_typeof(e.j->'api_key_enc')='string' THEN e.j->'api_key_enc' END,"
      " 'timeout_seconds',CASE WHEN jsonb_typeof(e.j->'timeout_seconds')='number' THEN e.j->'timeout_seconds' END,"
      " 'models',jsonb_build_array(jsonb_build_object('id',m.j->'id',"
      " 'context_window',CASE WHEN jsonb_typeof(m.j->'context_window') IN ('number','string') THEN m.j->'context_window' END,"
      " 'max_output_tokens',CASE WHEN jsonb_typeof(m.j->'max_output_tokens') IN ('number','string') THEN m.j->'max_output_tokens' END,"
      " 'fast_mode',CASE WHEN jsonb_typeof(m.j->'fast_mode')='boolean' THEN m.j->'fast_mode' END,"
      " 'openai_reasoning_effort',CASE WHEN jsonb_typeof(m.j->'openai_reasoning_effort')='string' THEN m.j->'openai_reasoning_effort' END)))))::text"
      " FROM e CROSS JOIN m WHERE jsonb_typeof(e.j->'base_url')='string' AND e.j->>'base_url' IN ($3,$4)"
      " AND (e.j->'api_key_enc' IS NULL OR jsonb_typeof(e.j->'api_key_enc') IN ('string','null'))"
      " AND COALESCE(octet_length(e.j->>'api_key_enc'),0)<=65536",4,ps,&row,e)||vr_db_result_rows(row)!=1U)goto done;
    raw=vr_db_result_value(row,0,0,&n);
    if(!raw||!n||n>REVIEW_SETTINGS_MAX)goto done;
    clear_n=n+YYJSON_PADDING_SIZE;cleartext=calloc(clear_n,1U);if(!cleartext){status=500;goto done;}
    memcpy(cleartext,raw,n);catalog=yyjson_read_opts(cleartext,n,YYJSON_READ_INSITU,NULL,NULL);if(!catalog)goto done;
    if(!vr_model_provider_resolve(yyjson_doc_get_root(p),yyjson_doc_get_root(catalog),pid,mid,provider,e))goto done;
    if(!provider->endpoint||strcmp(provider->endpoint,VR_REVIEW_TRUSTED_ENDPOINT)||
       !provider->id||strcmp(provider->id,VR_REVIEW_TRUSTED_PROVIDER_ID)||
       !provider->model||strcmp(provider->model,VR_REVIEW_TRUSTED_MODEL_ID))goto done;
    if(!active(cancel)){status=503;goto done;}
    vr_db_result_free(row);row=NULL;if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;status=200;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(catalog);vr_secret_compat_free(cleartext,clear_n);yyjson_doc_free(p);free(pid);free(mid);
    if(status!=200){vr_model_provider_clear(provider);fail(e,status,status==503?"review canceled":"AI review trusted selection not qualified");}
    return status;
}
#undef TRUSTED_CTE
static bool trusted_contains(const char *s,size_t n,const vr_model_provider *p){
    size_t k=p->api_key_length;if(!k||!s||n<k)return false;
    for(size_t i=0;i<=n-k;++i)if(!memcmp(s+i,p->api_key,k))return true;
    return false;
}
static bool trusted_strings(yyjson_val *v,const vr_model_provider *p,unsigned depth){
    if(depth>128U)return false;
    if(yyjson_is_str(v))return !trusted_contains(yyjson_get_str(v),yyjson_get_len(v),p);
    if(yyjson_is_obj(v)){
        size_t i,n;yyjson_val *k,*x;yyjson_obj_foreach(v,i,n,k,x)
            if(!trusted_strings(k,p,depth+1U)||!trusted_strings(x,p,depth+1U))return false;
    }else if(yyjson_is_arr(v)){
        size_t i,n;yyjson_val *x;yyjson_arr_foreach(v,i,n,x)if(!trusted_strings(x,p,depth+1U))return false;
    }
    return true;
}
static bool trusted_json(const char *s,size_t n,const vr_model_provider *p){
    if(!s||trusted_contains(s,n,p))return false;yyjson_doc *d=yyjson_read(s,n,0);
    bool ok=d&&trusted_strings(yyjson_doc_get_root(d),p,0);yyjson_doc_free(d);return ok;
}
/* Original generated user message embeds a second JSON document. Scan
 * decoded inner keys/values too, not only outer escaped message bytes. */
static bool trusted_prompt(const char *s,size_t n,const vr_model_provider *p){
    if(!trusted_json(s,n,p))return false;
    yyjson_doc *d=yyjson_read(s,n,0);if(!d)return false;
    yyjson_val *messages=yyjson_obj_get(yyjson_doc_get_root(d),"messages");
    yyjson_val *user=yyjson_arr_get(messages,2U);
    yyjson_val *role=yyjson_obj_get(user,"role"),*content=yyjson_obj_get(user,"content");
    bool ok=yyjson_is_str(role)&&yyjson_get_len(role)==4U&&!memcmp(yyjson_get_str(role),"user",4U)&&
        yyjson_is_str(content)&&trusted_json(yyjson_get_str(content),yyjson_get_len(content),p);
    yyjson_doc_free(d);return ok;
}
typedef struct {
    const trusted_origin *origin;const atomic_bool *cancel;curl_socket_t fd;
    char *body;size_t n,cap;bool opened,rejected,peer,overflow;
} trusted_capture;
static curl_socket_t trusted_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    trusted_capture *c=opaque;
    if(c->opened||!active(c->cancel)||purpose!=CURLSOCKTYPE_IPCXN||a->family!=AF_INET||
       a->addrlen!=sizeof(struct sockaddr_in)||a->socktype!=SOCK_STREAM||
       (a->protocol!=IPPROTO_TCP&&a->protocol!=0)){c->rejected=true;return CURL_SOCKET_BAD;}
    struct sockaddr_in addr;memcpy(&addr,&a->addr,sizeof(addr));
    if(addr.sin_family!=AF_INET||addr.sin_port!=htons(443)||addr.sin_addr.s_addr!=c->origin->pin.s_addr){
        c->rejected=true;return CURL_SOCKET_BAD;
    }
    curl_socket_t fd=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,a->protocol);
    if(fd!=CURL_SOCKET_BAD){c->opened=true;c->fd=fd;}return fd;
}
static int trusted_prereq(void *opaque,char *remote,char *local,int rp,int lp){
    (void)local;(void)lp;trusted_capture *c=opaque;struct sockaddr_in addr={0};socklen_t n=sizeof(addr);struct in_addr ip;
    if(!active(c->cancel)||!c->opened||c->peer||c->rejected||rp!=443||!remote||
       inet_pton(AF_INET,remote,&ip)!=1||ip.s_addr!=c->origin->pin.s_addr||
       getpeername(c->fd,(struct sockaddr*)&addr,&n)!=0||n!=sizeof(addr)||addr.sin_family!=AF_INET||
       addr.sin_port!=htons(443)||addr.sin_addr.s_addr!=c->origin->pin.s_addr){
        c->rejected=true;return CURL_PREREQFUNC_ABORT;
    }
    c->peer=true;return CURL_PREREQFUNC_OK;
}
static size_t trusted_collect(char *raw,size_t a,size_t b,void *opaque){
    trusted_capture *c=opaque;if(!active(c->cancel))return 0;
    if((a&&b>SIZE_MAX/a)||a*b>c->cap-c->n){c->overflow=true;return 0;}
    size_t n=a*b;memcpy(c->body+c->n,raw,n);c->n+=n;c->body[c->n]=0;return n;
}
static int trusted_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return active(((trusted_capture*)opaque)->cancel)?0:1;
}
static int64_t trusted_clock(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||
      (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U||t.tv_nsec<0||t.tv_nsec>=1000000000L)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
/* Private actual wire, one bounded attempt. No arbitrary callback,
 * origin, proxy, redirects or caller credentials. */
static bool trusted_fetch(const trusted_origin *origin,const vr_model_provider *p,
    const char *body,size_t length,uint64_t timeout,const atomic_bool *cancel,vr_model_result *result,vr_error *e){
    memset(result,0,sizeof(*result));result->outcome=VR_MODEL_LOCAL_ERROR;
    if(!cancel||!active(cancel)||timeout<10000U||timeout>120000U||!length||length>REVIEW_PROMPT_MAX||
       !p->endpoint||strcmp(p->endpoint,VR_REVIEW_TRUSTED_ENDPOINT)||!p->id||strcmp(p->id,VR_REVIEW_TRUSTED_PROVIDER_ID)||
       !p->model||strcmp(p->model,VR_REVIEW_TRUSTED_MODEL_ID)||p->api_key_length>16384U||
       (p->api_key_length&&!p->api_key)||!trusted_prompt(body,length,p)||
       trusted_contains(p->model,strlen(p->model),p)||trusted_contains(p->endpoint,strlen(p->endpoint),p))return false;
    for(size_t i=0;i<p->api_key_length;++i){unsigned char c=(unsigned char)p->api_key[i];if(c<32U||c>=127U)return false;}
    if(!vr_curl_runtime_init(e))return false;
    trusted_capture cap={.origin=origin,.cancel=cancel,.cap=REVIEW_RESPONSE_MAX};
    cap.body=calloc(cap.cap+1U,1U);if(!cap.body)return false;
    CURL *easy=curl_easy_init();struct curl_slist *headers=NULL,*pins=NULL,*next=NULL;
    char *authorization=NULL;size_t auth_n=0;bool observed=false;long code=0;
    if(!easy)goto done;
    headers=curl_slist_append(NULL,"Content-Type: application/json");if(!headers)goto done;
    next=curl_slist_append(headers,"Accept: application/json");if(!next)goto done;headers=next;
    pins=curl_slist_append(NULL,origin->resolve);if(!pins)goto done;
    if(p->api_key_length){
        const char prefix[]="Authorization: Bearer ";auth_n=sizeof(prefix)-1U+p->api_key_length;
        authorization=malloc(auth_n+1U);if(!authorization)goto done;
        memcpy(authorization,prefix,sizeof(prefix)-1U);memcpy(authorization+sizeof(prefix)-1U,p->api_key,p->api_key_length);authorization[auth_n]=0;
        next=curl_slist_append(headers,authorization);if(!next)goto done;headers=next;
    }
#define SET(k,v) do{if(curl_easy_setopt(easy,k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,VR_REVIEW_TRUSTED_ENDPOINT);SET(CURLOPT_RESOLVE,pins);SET(CURLOPT_PROTOCOLS_STR,"https");
    SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_MAXREDIRS,0L);
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);
    SET(CURLOPT_IPRESOLVE,(long)CURL_IPRESOLVE_V4);SET(CURLOPT_FRESH_CONNECT,1L);SET(CURLOPT_FORBID_REUSE,1L);
    SET(CURLOPT_TIMEOUT_MS,(long)timeout);SET(CURLOPT_CONNECTTIMEOUT_MS,(long)timeout);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_VERBOSE,0L);SET(CURLOPT_USERAGENT,"videoroll/0.1");
    SET(CURLOPT_OPENSOCKETFUNCTION,trusted_socket);SET(CURLOPT_OPENSOCKETDATA,&cap);
    SET(CURLOPT_PREREQFUNCTION,trusted_prereq);SET(CURLOPT_PREREQDATA,&cap);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,trusted_progress);SET(CURLOPT_XFERINFODATA,&cap);
    SET(CURLOPT_WRITEFUNCTION,trusted_collect);SET(CURLOPT_WRITEDATA,&cap);SET(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)cap.cap);
    SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_POST,1L);SET(CURLOPT_POSTFIELDS,body);SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)length);
#undef SET
    int64_t before=trusted_clock();if(before<0||!active(cancel))goto done;
    CURLcode rc=curl_easy_perform(easy);int64_t after=trusted_clock();
    char *peer=NULL,*effective=NULL;long port=0;struct in_addr actual;
    if(after<before||!active(cancel)||!cap.peer||cap.rejected||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&code)!=CURLE_OK||code<0||code>599||
       curl_easy_getinfo(easy,CURLINFO_PRIMARY_IP,&peer)!=CURLE_OK||!peer||inet_pton(AF_INET,peer,&actual)!=1||
       actual.s_addr!=origin->pin.s_addr||curl_easy_getinfo(easy,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=443||
       curl_easy_getinfo(easy,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!effective||strcmp(effective,VR_REVIEW_TRUSTED_ENDPOINT))goto done;
    result->status=code;result->elapsed_ms=(uint64_t)(after-before);
    if(cap.overflow||rc==CURLE_FILESIZE_EXCEEDED){result->outcome=VR_MODEL_OVERSIZED;result->oversized_declared=rc==CURLE_FILESIZE_EXCEEDED;}
    else if(rc!=CURLE_OK){
        switch(rc){
            case CURLE_OPERATION_TIMEDOUT:case CURLE_SEND_ERROR:result->outcome=VR_MODEL_TRANSPORT_ERROR;break;
            case CURLE_RECV_ERROR:case CURLE_PARTIAL_FILE:case CURLE_GOT_NOTHING:result->outcome=VR_MODEL_READ_ERROR;break;
            default:goto done;
        }
    }else if(code<200||code>=300)result->outcome=VR_MODEL_HTTP_ERROR;
    else if(!vr_model_decode_chat(cap.body,cap.n,false,cap.cap,&result->envelope,e)){
        if(e->code==VR_ERROR_OUT_OF_MEMORY)goto done;result->outcome=VR_MODEL_INVALID_JSON;
    }else{
        yyjson_val *root=yyjson_doc_get_root(result->envelope);
        if(!trusted_strings(root,p,0)||trusted_contains(cap.body,cap.n,p))goto done;
        yyjson_val *value=yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root,"choices"),0),"message"),"content");
        if(yyjson_is_str(value)){
            const char *s=yyjson_get_str(value);size_t n=yyjson_get_len(value);
            yyjson_doc *inner=yyjson_read(s,n,0);
            if(inner){bool guard=trusted_strings(yyjson_doc_get_root(inner),p,0);yyjson_doc_free(inner);if(!guard)goto done;}
        }
        result->outcome=VR_MODEL_SUCCESS;
    }
    observed=true;
done:
    if(easy)curl_easy_cleanup(easy);
    for(struct curl_slist *h=headers;h;h=h->next)if(h->data)vr_crypto_clear(h->data,strlen(h->data));
    curl_slist_free_all(headers);curl_slist_free_all(pins);vr_secret_compat_free(authorization,auth_n);
    vr_crypto_clear(cap.body,cap.cap+1U);free(cap.body);
    if(!observed){yyjson_doc_free(result->envelope);memset(result,0,sizeof(*result));result->outcome=VR_MODEL_LOCAL_ERROR;}
    return observed;
}
