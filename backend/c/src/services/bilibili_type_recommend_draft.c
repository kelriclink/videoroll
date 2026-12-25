#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_type_recommend_draft.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/bilibili_type.h"
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"
#include "videoroll/model_usage.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "subtitle_request.h"
#include <curl/curl.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define PARTITION_MAX (2U*1024U*1024U)
#define MODEL_MAX (128U*1024U)
#define SETTING_MAX (2U*1024U*1024U)
#define COOKIE "SESSDATA=b115-fixture-only; bili_jct=b115-not-real"
#define TOKEN "b115-fixture-token-not-real"
#define OFFICIAL "https://member.bilibili.com/x/vupre/web/archive/pre"
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool invalid(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
void vr_bili_recommend_clear_draft(vr_bili_recommend_input *in){
    if(!in)return;if(in->text){vr_crypto_clear(in->text,in->text_length+1U);free(in->text);}memset(in,0,sizeof(*in));
}
bool vr_bili_recommend_parse_draft(const char *raw,size_t n,vr_bili_recommend_input *out,vr_error *e){
    if(!out)return false;memset(out,0,sizeof(*out));
    yyjson_doc *d=raw&&n&&n<=2U*1024U*1024U?yyjson_read(raw,n,0):NULL;
    yyjson_val *root=d?yyjson_doc_get_root(d):NULL,*task=NULL,*text=NULL;bool ok=yyjson_is_obj(root);
    if(ok){
        yyjson_obj_iter it=yyjson_obj_iter_with(root);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&it))){
            size_t len=yyjson_get_len(key);const char *s=yyjson_get_str(key);
            if(len==7U&&!memcmp(s,"task_id",7U)){if(task){ok=false;break;}task=yyjson_obj_iter_get_val(key);}
            else if(len==4U&&!memcmp(s,"text",4U)){if(text){ok=false;break;}text=yyjson_obj_iter_get_val(key);}
        }
    }
    if(ok&&task&&!yyjson_is_null(task)){
        ok=yyjson_is_str(task)&&vr_subtitle_uuid(yyjson_get_str(task),yyjson_get_len(task),out->task);
    }
    if(ok&&text&&!yyjson_is_null(text)){
        size_t len=yyjson_get_len(text);const char *s=yyjson_get_str(text);
        if(!s||memchr(s,0,len))ok=false;
        else {out->text=malloc(len+1U);if(out->text){memcpy(out->text,s,len);out->text[len]=0;out->text_length=len;}else ok=false;}
    }
    yyjson_doc_free(d);
    if(!ok){vr_bili_recommend_clear_draft(out);return invalid(e,VR_ERROR_INVALID_ARGUMENT,"invalid Bilibili type recommendation request");}
    return true;
}
static bool distinct(const char *a,const char *b){
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
}
static bool isolated(const char *m){
    char id[37];return m&&vr_subtitle_uuid(m,strlen(m),id)&&!strcmp(id,m)&&
       distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt");
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool marker_tx(vr_db_transaction *tx,const char *m,vr_db_result **r,vr_error *e){
    if(!query(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS(SELECT 1 FROM app_settings "
      "WHERE key='b115.synthetic.bili-type' AND value_json=to_jsonb($1::text))",1,&m,r,e))return false;
    const char *v=vr_db_result_rows(*r)==1U?vr_db_result_value(*r,0,0,NULL):NULL;
    return v&&!strcmp(v,"t");
}
static bool begin(vr_db_pool *db,const char *m,const atomic_bool *cancel,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return db&&active(cancel)&&isolated(m)&&vr_db_transaction_begin(db,tx,e)&&
        query(*tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL,r,e)&&
        query(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&marker_tx(*tx,m,r,e);
}
static bool copy(vr_db_result *r,size_t column,char **out,size_t *n,bool nullable){
    *out=NULL;*n=0;const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,column,n):NULL;
    if(!v)return nullable;
    if(*n>SETTING_MAX||memchr(v,0,*n))return false;
    *out=strndup(v,*n);return *out!=NULL;
}
static void clear(char **p,size_t n){if(*p){vr_crypto_clear(*p,n+1U);free(*p);*p=NULL;}}
static int status(vr_error *e){switch(e->code){case VR_ERROR_INVALID_ARGUMENT:return 400;case VR_ERROR_NOT_FOUND:return 404;case VR_ERROR_UNAVAILABLE:return 502;case VR_ERROR_CONFLICT:return 409;default:return 500;}}
typedef struct {char *profile,*translation,*catalog,*summary;size_t pn,tn,cn,sn;} snapshot;
static void snapshot_clear(snapshot *s){clear(&s->profile,s->pn);clear(&s->translation,s->tn);clear(&s->catalog,s->cn);clear(&s->summary,s->sn);}
static int snapshot_read(vr_db_pool *db,const char *m,const vr_bili_recommend_input *in,unsigned model_port,const atomic_bool *cancel,snapshot *s,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int result=500;
    if(!begin(db,m,cancel,&tx,&r,e)){result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili recommendation fixture not qualified");goto done;}
    /* Original credential prerequisite precedes provider/text. Only exact
     * dummy marker cookie may be used: never select or decode a stored
     * real credential or silently replace it with a test cookie. */
    if(!query(tx,"WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.auth'),'{}'::jsonb) j) "
      "SELECT CASE WHEN j->>'cookie_enc'=$1 THEN 'fixture' WHEN COALESCE(j->>'cookie_enc','')='' AND COALESCE(j->>'sessdata_enc','')='' AND COALESCE(j->>'bili_jct_enc','')='' THEN 'missing' ELSE 'held' END FROM v",
       1,(const char *const[]){"dbplain:v1:" COOKIE},&r,e))goto done;
    const char *cookie=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    if(!cookie)goto done;
    if(!strcmp(cookie,"missing")){result=400;invalid(e,VR_ERROR_INVALID_ARGUMENT,"bilibili cookie is not set");goto done;}
    if(strcmp(cookie,"fixture")){result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili real credential transport not qualified");goto done;}
    /* Whole stored values are bounded and depth checked in the DB;
     * only required scalar projections ever cross the result boundary. */
    char task_key[64];const char *key_param=NULL;
    if(*in->task){(void)snprintf(task_key,sizeof(task_key),"bilibili.tags.%s",in->task);key_param=task_key;}
    if(!query(tx,
      "WITH RECURSIVE roots AS MATERIALIZED (SELECT value_json node FROM app_settings WHERE key IN "
      "('bilibili.auth','subtitle.auto_profile','subtitle.translate','subtitle.model_providers') OR key=$1), "
      "bounded AS (SELECT node FROM roots WHERE octet_length(node::text)<=2097152), "
      "walk(node,depth) AS (SELECT node,1 FROM bounded UNION ALL SELECT child.node,w.depth+1 FROM walk w "
      "CROSS JOIN LATERAL (SELECT value AS node FROM jsonb_each(CASE WHEN jsonb_typeof(w.node)='object' THEN w.node ELSE '{}'::jsonb END) "
      "UNION ALL SELECT value FROM jsonb_array_elements(CASE WHEN jsonb_typeof(w.node)='array' THEN w.node ELSE '[]'::jsonb END)) child "
      "WHERE w.depth<128) "
      "SELECT NOT EXISTS(SELECT 1 FROM roots WHERE octet_length(node::text)>2097152) "
      "AND NOT EXISTS(SELECT 1 FROM walk WHERE depth>=128) ",1,&key_param,&r,e))goto done;
    const char *bound=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    if(!bound||strcmp(bound,"t")){result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili stored settings exceed fixture bounds");goto done;}
    if(!query(tx,
      "WITH v AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) p, "
      "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}'::jsonb) t) "
      "SELECT jsonb_build_object('translate_provider',CASE WHEN jsonb_typeof(p->'translate_provider') IN ('string') THEN p->'translate_provider' ELSE 'null'::jsonb END,'translate_model_provider_id',CASE WHEN jsonb_typeof(p->'translate_model_provider_id') IN ('string') THEN p->'translate_model_provider_id' ELSE 'null'::jsonb END,'translate_model_id',CASE WHEN jsonb_typeof(p->'translate_model_id') IN ('string') THEN p->'translate_model_id' ELSE 'null'::jsonb END)::text,jsonb_build_object('default_provider',CASE WHEN jsonb_typeof(t->'default_provider') IN ('string') THEN t->'default_provider' ELSE 'null'::jsonb END)::text FROM v ",0,NULL,&r,e)||
       !copy(r,0,&s->profile,&s->pn,false)||!copy(r,1,&s->translation,&s->tn,false)){
        result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili provider settings outside fixture bounds");goto done;}
    /* B97 and original provider selector determine the one selected row
     * before catalog bytes are returned. No unused provider/model or
     * arbitrary catalog key is selected by the database. */
    char *request=NULL,*selected_provider=NULL,*selected_model=NULL;
    yyjson_doc *profile_doc=NULL,*request_doc=NULL;
    result=vr_bili_type_provider_request(s->profile,s->pn,s->translation,s->tn,&request,e);
    if(result!=200){free(request);goto done;}
    profile_doc=yyjson_read(s->profile,s->pn,0);request_doc=yyjson_read(request,strlen(request),0);
    const char *requested_provider=request_doc?yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(request_doc),"provider_id")):NULL;
    const char *requested_model=request_doc?yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(request_doc),"model_id")):NULL;
    bool selected=profile_doc&&requested_provider&&requested_model&&vr_model_provider_select(yyjson_doc_get_root(profile_doc),requested_provider,requested_model,&selected_provider,&selected_model,e);
    yyjson_doc_free(profile_doc);yyjson_doc_free(request_doc);free(request);
    if(!selected){free(selected_provider);free(selected_model);result=status(e);goto done;}
    char base[96],endpoint[128];
    (void)snprintf(base,sizeof(base),"http://127.0.0.1:%u/v1",model_port);
    (void)snprintf(endpoint,sizeof(endpoint),"http://127.0.0.1:%u/v1/chat/completions",model_port);
    const char *cp[]={selected_provider,selected_model,"dbplain:v1:" TOKEN,base,endpoint};
    bool read=query(tx,
      "WITH c AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}'::jsonb) j), "
      "a AS (SELECT CASE WHEN jsonb_typeof(j->'providers')='array' THEN j->'providers' ELSE '[]'::jsonb END arr FROM c), "
      "e AS (SELECT p.j FROM a CROSS JOIN LATERAL jsonb_array_elements(arr) WITH ORDINALITY p(j,ord) "
      "WHERE jsonb_typeof(p.j->'id')='string' AND p.j->>'id'=$1 ORDER BY p.ord LIMIT 1), "
      "m AS (SELECT x.j FROM e CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(e.j->'models')='array' THEN e.j->'models' ELSE '[]'::jsonb END) "
      "WITH ORDINALITY x(j,ord) WHERE jsonb_typeof(x.j->'id')='string' AND x.j->>'id'=$2 ORDER BY x.ord LIMIT 1) "
      "SELECT CASE WHEN (SELECT jsonb_array_length(arr) FROM a)>200 THEN 'catalog_limit' "
      "WHEN EXISTS(SELECT 1 FROM e WHERE COALESCE(CASE WHEN jsonb_typeof(j->'api_key_enc')='string' THEN j->>'api_key_enc' END,'') NOT IN ('',$3) "
      "OR (jsonb_typeof(j->'base_url')='string' AND j->>'base_url' NOT IN ($4,$5))) THEN 'held' ELSE 'ok' END, "
      "CASE WHEN (SELECT jsonb_array_length(arr) FROM a)>200 OR EXISTS(SELECT 1 FROM e WHERE COALESCE(CASE WHEN jsonb_typeof(j->'api_key_enc')='string' THEN j->>'api_key_enc' END,'') NOT IN ('',$3) "
      "OR (jsonb_typeof(j->'base_url')='string' AND j->>'base_url' NOT IN ($4,$5))) THEN NULL "
      "ELSE jsonb_build_object('providers',COALESCE((SELECT jsonb_agg(jsonb_build_object('id',CASE WHEN jsonb_typeof(e.j->'id') IN ('string') THEN e.j->'id' ELSE 'null'::jsonb END,'base_url',CASE WHEN jsonb_typeof(e.j->'base_url') IN ('string') THEN e.j->'base_url' ELSE 'null'::jsonb END,'api_type',CASE WHEN jsonb_typeof(e.j->'api_type') IN ('string') THEN e.j->'api_type' ELSE 'null'::jsonb END,'api_key_enc',CASE WHEN jsonb_typeof(e.j->'api_key_enc') IN ('string') THEN e.j->'api_key_enc' ELSE 'null'::jsonb END,'timeout_seconds',CASE WHEN jsonb_typeof(e.j->'timeout_seconds') IN ('number') THEN e.j->'timeout_seconds' ELSE 'null'::jsonb END)||jsonb_build_object('models',COALESCE((SELECT jsonb_agg(jsonb_build_object('id',CASE WHEN jsonb_typeof(m.j->'id') IN ('string') THEN m.j->'id' ELSE 'null'::jsonb END,'context_window',CASE WHEN jsonb_typeof(m.j->'context_window') IN ('string','number') THEN m.j->'context_window' ELSE 'null'::jsonb END,'max_output_tokens',CASE WHEN jsonb_typeof(m.j->'max_output_tokens') IN ('string','number') THEN m.j->'max_output_tokens' ELSE 'null'::jsonb END,'fast_mode',CASE WHEN jsonb_typeof(m.j->'fast_mode') IN ('boolean') THEN m.j->'fast_mode' ELSE 'null'::jsonb END,'openai_reasoning_effort',CASE WHEN jsonb_typeof(m.j->'openai_reasoning_effort') IN ('string') THEN m.j->'openai_reasoning_effort' ELSE 'null'::jsonb END)) FROM m),'[]'::jsonb))) FROM e),'[]'::jsonb))::text END ",5,cp,&r,e);
    free(selected_provider);free(selected_model);
    if(!read){result=500;goto done;}
    const char *guard=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    if(!guard){result=500;goto done;}
    if(!strcmp(guard,"catalog_limit")){result=400;invalid(e,VR_ERROR_INVALID_ARGUMENT,"provider catalog exceeds configured limit");goto done;}
    if(strcmp(guard,"ok")||!copy(r,1,&s->catalog,&s->cn,false)){result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili selected provider outside isolated fixture bounds");goto done;}
    if(*in->task){
        char key[64];(void)snprintf(key,sizeof(key),"bilibili.tags.%s",in->task);
        if(!query(tx,"SELECT COALESCE(jsonb_typeof(value_json->'summary') IN ('string','number','boolean','null') AND octet_length(value_json->>'summary')<=2097152,true),"
          "CASE WHEN jsonb_typeof(value_json->'summary') IN ('string','number','boolean') AND octet_length(value_json->>'summary')<=2097152 THEN NULLIF(btrim(value_json->>'summary'),'') END FROM app_settings WHERE key=$1",1,(const char *const[]){key},&r,e))goto done;
        if(vr_db_result_rows(r)){
            const char *bound=vr_db_result_value(r,0,0,NULL);
            if(!bound||strcmp(bound,"t")||!copy(r,1,&s->summary,&s->sn,true)){result=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili summary exceeds fixture bound");goto done;}
        }
    }
    result=active(cancel)?200:409;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(result!=200)snapshot_clear(s);return result;
}
static bool marker_now(vr_db_pool *db,const char *m,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=begin(db,m,cancel,&tx,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
typedef struct {char *data;size_t n;const atomic_bool *cancel;unsigned port;} partition;
static size_t capture(char *raw,size_t a,size_t b,void *opaque){
    partition *p=opaque;if(!active(p->cancel)||(a&&b>SIZE_MAX/a))return 0;
    size_t n=a*b;if(n>PARTITION_MAX-p->n)return 0;
    memcpy(p->data+p->n,raw,n);p->n+=n;p->data[p->n]=0;return n;
}
static int progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return active(((partition*)opaque)->cancel)?0:1;
}
static curl_socket_t dial(void *opaque,curlsocktype purpose,struct curl_sockaddr *addr){
    const partition *p=opaque;
    if(purpose!=CURLSOCKTYPE_IPCXN||!active(p->cancel)||addr->family!=AF_INET||addr->addrlen!=sizeof(struct sockaddr_in))return CURL_SOCKET_BAD;
    struct sockaddr_in sin;memcpy(&sin,&addr->addr,sizeof(sin));
    if(ntohs(sin.sin_port)!=p->port||sin.sin_addr.s_addr!=htonl(INADDR_LOOPBACK))return CURL_SOCKET_BAD;
    return socket(addr->family,addr->socktype|SOCK_CLOEXEC,addr->protocol);
}
static bool partition_fetch(unsigned port,const atomic_bool *cancel,partition *out,vr_error *e){
    /* Original fixed source OFFICIAL (see macro above). Only exact
     * URI path/query forwarded to separately owned numeric loopback. */
    if(!active(cancel)||!vr_curl_runtime_init(e))return false;
    out->data=malloc(PARTITION_MAX+1U);out->cancel=cancel;out->port=port;
    if(!out->data)return false;
    struct timespec now;if(clock_gettime(CLOCK_REALTIME,&now)!=0)return false;
    char url[160];int n=snprintf(url,sizeof(url),"http://127.0.0.1:%u/x/vupre/web/archive/pre?ts=%" PRId64,port,
      (int64_t)now.tv_sec*1000+(int64_t)now.tv_nsec/1000000);
    if(n<0||(size_t)n>=sizeof(url))return false;
    CURL *c=curl_easy_init();bool ok=false;long code=0;
    if(!c)goto done;
#define SET(k,v) do{if(curl_easy_setopt(c,k,v)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url);SET(CURLOPT_PROTOCOLS_STR,"http");SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_PROXY,"");
    SET(CURLOPT_TIMEOUT_MS,15000L);SET(CURLOPT_CONNECTTIMEOUT_MS,15000L);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_USERAGENT,"videoroll/0.1");SET(CURLOPT_COOKIE,COOKIE);SET(CURLOPT_OPENSOCKETFUNCTION,dial);SET(CURLOPT_OPENSOCKETDATA,out);
    SET(CURLOPT_NOPROGRESS,0L);SET(CURLOPT_XFERINFOFUNCTION,progress);SET(CURLOPT_XFERINFODATA,out);
    SET(CURLOPT_WRITEFUNCTION,capture);SET(CURLOPT_WRITEDATA,out);SET(CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)PARTITION_MAX);
#undef SET
    ok=curl_easy_perform(c)==CURLE_OK&&curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&code)==CURLE_OK&&code>=200&&code<300&&active(cancel);
done:if(c)curl_easy_cleanup(c);
    if(!ok)invalid(e,VR_ERROR_UNAVAILABLE,"Bilibili metadata service rejected the request");return ok;
}
static bool enough_text(const snapshot *s,const vr_bili_recommend_input *in,vr_error *e){
    const char *text=s->sn?s->summary:in->text;size_t n=s->sn?s->sn:in->text_length,start=0,trimmed=0;
    if(!text||!vr_management_trim_unicode_space(text,n,&start,&trimmed)||!trimmed)
        return invalid(e,VR_ERROR_INVALID_ARGUMENT,"missing text (and no task summary found)");
    return true;
}
static bool provider_endpoint(const vr_model_provider *p,unsigned port){
    char expected[80];int n=snprintf(expected,sizeof(expected),"http://127.0.0.1:%u/v1/chat/completions",port);
    return n>0&&(size_t)n<sizeof(expected)&&p->endpoint&&!strcmp(p->endpoint,expected)&&
       (!p->api_key_length||(p->api_key_length==strlen(TOKEN)&&p->api_key&&!memcmp(p->api_key,TOKEN,p->api_key_length)));
}
int vr_bili_recommend_draft(vr_db_pool *db,bool enabled,const char *m,unsigned partition_port,unsigned model_port,
    const char *raw,size_t length,const atomic_bool *cancel,char **response,vr_error *e){
    if(!response)return 500;*response=NULL;
    if(!enabled||!isolated(m)||!partition_port||partition_port>65535U||!model_port||model_port>65535U||partition_port==model_port){
        invalid(e,VR_ERROR_CONFLICT,"Bilibili recommendation transport not qualified");return 409;}
    vr_bili_recommend_input in={0};snapshot s={0};vr_model_provider p={0};vr_bili_type_context *ctx=NULL;vr_model_client *client=NULL;
    yyjson_doc *profile=NULL,*catalog=NULL,*selection=NULL;char *choose=NULL,*request=NULL;partition part={0};
    int rc=500;
    if(!vr_bili_recommend_parse_draft(raw,length,&in,e)){rc=400;goto done;}
    rc=snapshot_read(db,m,&in,model_port,cancel,&s,e);if(rc!=200)goto done;
    rc=vr_bili_type_provider_request(s.profile,s.pn,s.translation,s.tn,&choose,e);if(rc!=200)goto done;
    profile=yyjson_read(s.profile,s.pn,0);catalog=yyjson_read(s.catalog,s.cn,0);selection=yyjson_read(choose,strlen(choose),0);
    if(!profile||!catalog||!selection){rc=500;goto done;}
    yyjson_val *v=yyjson_doc_get_root(selection);
    const char *provider=yyjson_get_str(yyjson_obj_get(v,"provider_id")),*model=yyjson_get_str(yyjson_obj_get(v,"model_id"));
    if(!provider||!model||!vr_model_provider_resolve(yyjson_doc_get_root(profile),yyjson_doc_get_root(catalog),provider,model,&p,e)){rc=status(e);goto done;}
    if(!provider_endpoint(&p,model_port)){rc=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili model destination not qualified");goto done;}
    if(!enough_text(&s,&in,e)){rc=400;goto done;}
    if(!marker_now(db,m,cancel,e)||!partition_fetch(partition_port,cancel,&part,e)){rc=502;goto done;}
    vr_bili_type_model resolved={p.model,p.api_type,p.fast_mode,p.reasoning_effort,p.max_output_tokens!=0,p.max_output_tokens};
    if(!vr_bili_type_prepare(part.data,part.n,s.summary,s.sn,in.text,in.text_length,&resolved,&ctx,&request,e)){rc=status(e);goto done;}
    if(!marker_now(db,m,cancel,e)){rc=409;goto done;}
    uint64_t timeout=p.timeout_seconds>120U?120U:p.timeout_seconds;timeout*=1000U;
    if(!vr_model_client_start(p.endpoint,p.api_key,p.api_key_length,request,strlen(request),MODEL_MAX,timeout,&client,e)){
        /* Setup failure is not an observed provider attempt. */
        rc=500;goto done;
    }
    struct timespec started,now;
    bool clock_ok=clock_gettime(CLOCK_MONOTONIC,&started)==0;
    while(vr_model_client_result(client)->outcome==VR_MODEL_PENDING){
        if(!clock_ok||clock_gettime(CLOCK_MONOTONIC,&now)!=0||
           (int64_t)now.tv_sec-(int64_t)started.tv_sec>(int64_t)(timeout/1000U)+2||!active(cancel)){
            vr_model_client_cancel(client);rc=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili model attempt locally interrupted");goto done;
        }
        if(!vr_model_client_poll(client,100U,e)){vr_model_client_cancel(client);rc=500;goto done;}
    }
    const vr_model_result *result=vr_model_client_result(client);
    if(!active(cancel)||!result||result->outcome==VR_MODEL_CANCELED){
        rc=409;invalid(e,VR_ERROR_CONFLICT,"Bilibili model attempt locally interrupted");goto done;
    }
    switch(result->outcome){
        case VR_MODEL_SUCCESS:case VR_MODEL_TRANSPORT_ERROR:case VR_MODEL_HTTP_ERROR:
        case VR_MODEL_OVERSIZED:case VR_MODEL_READ_ERROR:case VR_MODEL_INVALID_JSON:break;
        default:rc=500;invalid(e,VR_ERROR_INTERNAL,"Bilibili model attempt has no observed terminal provider result");goto done;
    }
    if(!marker_now(db,m,cancel,e)){rc=409;goto done;}
    /* Original usage is best-effort per actual model attempt; no prompt,
     * reply, cookie, key, credential or path is logged/serialized. */
    vr_error ignored={0};(void)vr_model_usage_record(db,p.endpoint,p.model,"bilibili_type_recommend",*in.task?in.task:NULL,result,&ignored);
    const char *content=NULL;size_t n=0;bool available=result&&result->outcome==VR_MODEL_SUCCESS;
    if(available&&result->envelope){
        yyjson_val *root=yyjson_doc_get_root(result->envelope),*msg=yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root,"choices"),0),"message");
        yyjson_val *text=yyjson_obj_get(msg,"content");if(yyjson_is_str(text)){content=yyjson_get_str(text);n=yyjson_get_len(text);}
    }
    rc=vr_bili_type_choose(ctx,available,content,n,response,e)?200:500;
done:
    vr_model_client_free(client);vr_bili_type_context_free(ctx);vr_model_provider_clear(&p);
    yyjson_doc_free(profile);yyjson_doc_free(catalog);yyjson_doc_free(selection);free(choose);
    if(request){vr_crypto_clear(request,strlen(request));free(request);}
    if(part.data){vr_crypto_clear(part.data,PARTITION_MAX+1U);free(part.data);}
    snapshot_clear(&s);vr_bili_recommend_clear_draft(&in);
    if(rc!=200){free(*response);*response=NULL;}return rc;
}
