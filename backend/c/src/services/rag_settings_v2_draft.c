#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_settings_v2_draft.h"
#include <stdlib.h>
static bool authority_available(void){return false;}
#if defined(VR_WITH_RAG_SETTINGS_V2_DRAFT) && VR_WITH_RAG_SETTINGS_V2_DRAFT == 1
#include "yyjson.h"
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <errno.h>
#define BODY_CAP 4096U
#define VIEW_CAP 65536U
typedef struct {
    const unsigned char *marker;
    vr_db_pool *db;const vr_config *cfg;
    const vr_rag_settings_v2_request *req;
    pid_t pid;pthread_t thread;
    dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],db_marker[128],expected_digest[65];
    int32_t attempted_version;
    bool private_db,private_namespaces,sole_client,tainted,attempt_active;
} rag_owner;
struct vr_rag_settings_v2_request {
    const unsigned char *marker;rag_owner *owner;
    const char *method,*target,*body;
    size_t method_len,target_len,body_len;
    const atomic_bool *cancel,*stopping;
    bool raw_exact,protected_authenticated,json_mime,body_complete;
    atomic_bool consumed;
};
static unsigned char owner_marker,request_marker;
static rag_owner *registered=NULL; /* no constructor/issuer */
static bool current(const rag_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_rag_settings_v2_request *r){
    struct stat m,n;
    return o&&o==registered&&!o->tainted&&o->marker==&owner_marker&&r&&r->marker==&request_marker&&
        o->req==r&&r->owner==o&&db&&cfg&&o->db==db&&o->cfg==cfg&&o->pid==getpid()&&pthread_equal(o->thread,pthread_self())&&
        o->private_db&&o->private_namespaces&&o->sole_client&&o->system_id[0]&&memchr(o->system_id,0,sizeof(o->system_id))&&
        o->db_marker[0]&&memchr(o->db_marker,0,sizeof(o->db_marker))&&!stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&
        m.st_dev==o->mnt_dev&&m.st_ino==o->mnt_ino&&n.st_dev==o->net_dev&&n.st_ino==o->net_ino;
}
static bool alive(const rag_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_rag_settings_v2_request *r){
    return current(o,db,cfg,r)&&r->cancel&&r->stopping&&!atomic_load(r->cancel)&&!atomic_load(r->stopping);
}
static bool rows(vr_db_result *r,size_t cols,size_t count){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_columns(r)==cols&&vr_db_result_rows(r)==count;
}
static bool cell(vr_db_result *r,size_t row,size_t col,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,row,col,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);
}
static bool cmd(vr_db_transaction *tx,const char *s,int count,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,s,count,p,&r,e);vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const rag_owner *o,vr_error *e){
    const char *const p[]={o->system_id,o->db_marker};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT (current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b215.synthetic.rag_settings' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE backend_type='client backend' AND pid<>pg_backend_pid()))::text",
        2,p,&r,e)&&rows(r,1,1)&&cell(r,0,0,"true");
    vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,const rag_owner *o,vr_db_transaction **tx,bool readonly,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&(!readonly||cmd(*tx,"SET TRANSACTION READ ONLY",0,NULL,e))&&
        cmd(*tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,e)&&identity(*tx,o,e);
}
static bool i32(vr_db_result *r,int32_t *out){
    size_t n=0;const char *s=vr_db_result_value(r,0,0,&n);if(!s||!n||n>12U)return false;
    errno=0;char *end=NULL;intmax_t v=strtoimax(s,&end,10);
    if(errno||end!=s+n||v<INT32_MIN||v>INT32_MAX)return false;
    *out=(int32_t)v;return true;
}
static bool nameeq(yyjson_val *k,const char *name){
    return yyjson_is_str(k)&&yyjson_get_len(k)==strlen(name)&&!memcmp(yyjson_get_str(k),name,strlen(name));
}
static bool collection(yyjson_val *v){
    if(!yyjson_is_str(v))return false;size_t n=yyjson_get_len(v);const char *s=yyjson_get_str(v);
    if(!n||n>96U)return false;
    for(size_t i=0;i<n;i++){char c=s[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;}
    return true;
}
static bool scalar_patch(yyjson_val *k,yyjson_val *v){
    static const char *const flags[]={"enabled","use_embedding","research_enabled","research_blocking","wiki_enabled","page_text_enabled","learn_pending"};
    static const char *const counts[]={"max_items","max_context_chars","max_research_steps","max_web_searches"};
    for(size_t i=0;i<sizeof(flags)/sizeof(flags[0]);i++)if(nameeq(k,flags[i]))return yyjson_is_bool(v);
    for(size_t i=0;i<sizeof(counts)/sizeof(counts[0]);i++)if(nameeq(k,counts[i]))
        return yyjson_is_uint(v)&&yyjson_get_uint(v)<=1000000U;
    return nameeq(k,"collection")&&collection(v);
}
static unsigned decode(const char *raw,size_t n,int32_t *version,char **patch){
    if(!raw||!n||n>BODY_CAP)return 400U;
    yyjson_doc *doc=yyjson_read(raw,n,0);if(!doc)return 400U;
    yyjson_val *root=yyjson_doc_get_root(doc),*expected=NULL,*value=NULL,*k,*v;
    size_t i,count;unsigned status=422U;
    if(!yyjson_is_obj(root)){status=501U;goto done;}
    yyjson_obj_foreach(root,i,count,k,v){
        if(nameeq(k,"expected_version")){if(expected)goto done;expected=v;}
        else if(nameeq(k,"value")){if(value)goto done;value=v;}
        /* serde ignores unknown top-level wrapper fields */
    }
    if(!yyjson_is_int(expected)||!yyjson_is_obj(value))goto done;
    int64_t ver=yyjson_is_uint(expected)?(yyjson_get_uint(expected)<=INT32_MAX?(int64_t)yyjson_get_uint(expected):INT64_MAX):yyjson_get_sint(expected);
    if(ver<INT32_MIN||ver>INT32_MAX)goto done;
    /* Original patch value is serde Value last-wins. Only the known
     * scalar subset is qualified; duplicate keys are conservatively held
     * rather than broaden credential or nested arbitrary writes. */
    if(yyjson_obj_size(value)>12U){status=501U;goto done;}
    yyjson_obj_foreach(value,i,count,k,v){
        if(!scalar_patch(k,v)){status=501U;goto done;}
        yyjson_obj_iter it=yyjson_obj_iter_with(value);size_t seen=0;yyjson_val *other;
        while((other=yyjson_obj_iter_next(&it)))if(yyjson_get_len(other)==yyjson_get_len(k)&&
            !memcmp(yyjson_get_str(other),yyjson_get_str(k),yyjson_get_len(k)))seen++;
        if(seen!=1U){status=501U;goto done;}
    }
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *copy=out?yyjson_val_mut_copy(out,value):NULL;
    if(!copy){yyjson_mut_doc_free(out);status=500U;goto done;}
    yyjson_mut_doc_set_root(out,copy);size_t written=0;char *encoded=yyjson_mut_write(out,0,&written);yyjson_mut_doc_free(out);
    if(!encoded||written>BODY_CAP){free(encoded);status=500U;goto done;}
    *patch=encoded;*version=(int32_t)ver;status=200U;
done:yyjson_doc_free(doc);return status;
}
/* Secure mask is performed inside PostgreSQL before any credential bytes
 * cross to the worker. Unknown keys/nested shape and nonblank endpoint are
 * held rather than exposing arbitrary values. Only selected fixed row. */
#define QUALIFY_ROW \
    " shape AS MATERIALIZED (SELECT version,value_json,CASE WHEN jsonb_typeof(value_json)='object' AND octet_length(value_json::text)<=4194304" \
    " THEN value_json ELSE '{}'::jsonb END AS obj FROM selected)," \
    " parts AS MATERIALIZED (SELECT key,value FROM shape CROSS JOIN LATERAL jsonb_each(obj))," \
    " masks AS (SELECT COALESCE(bool_and(CASE" \
    " WHEN key IN ('enabled','use_embedding','research_enabled','research_blocking','wiki_enabled','page_text_enabled','learn_pending') THEN jsonb_typeof(value)='boolean'" \
    " WHEN key IN ('max_items','max_context_chars','max_research_steps','max_web_searches') THEN value::text ~ '^(0|[1-9][0-9]{0,5}|1000000)$'" \
    " WHEN key='collection' THEN jsonb_typeof(value)='string' AND (value#>>'{}') ~ '^[A-Za-z0-9_-]{1,96}$'" \
    " WHEN key IN ('research_provider_id','research_model_id') THEN value='null'::jsonb OR (jsonb_typeof(value)='string' AND (value#>>'{}') ~ '^[A-Za-z0-9_./:-]{1,128}$')" \
    " WHEN key='web_search_endpoint' THEN value='null'::jsonb" \
    " WHEN key='web_search_api_key' THEN true ELSE false END),true) AS qualified," \
    " COALESCE(jsonb_object_agg(key,CASE WHEN key='web_search_api_key' THEN jsonb_build_object('configured',value<>'null'::jsonb AND value<>'\"\"'::jsonb) ELSE value END),'{}'::jsonb) AS masked FROM parts)" \
    " SELECT version::text,CASE WHEN version IS NOT NULL AND jsonb_typeof(value_json)='object' AND octet_length(value_json::text)<=4194304 AND qualified" \
    " THEN jsonb_build_object('section','rag','key','subtitle.rag','version',version,'source','app_settings','value',masked)::text END," \
    " CASE WHEN qualified AND jsonb_typeof(value_json)='object' AND octet_length(value_json::text)<=4194304" \
    " THEN encode(sha256(convert_to((value_json||$1::jsonb)::text,'UTF8')),'hex') END FROM shape CROSS JOIN masks"
static const char view_sql[]=
    "WITH selected AS MATERIALIZED (SELECT version,value_json FROM app_settings WHERE key='subtitle.rag')," QUALIFY_ROW;
static const char lock_sql[]=
    "WITH selected AS MATERIALIZED (SELECT version,value_json FROM app_settings WHERE key='subtitle.rag' FOR UPDATE)," QUALIFY_ROW;
static bool digest_copy(vr_db_result *r,char out[65]){
    size_t n=0;const char *s=vr_db_result_value(r,0,2,&n);
    if(!s||n!=64U)return false;
    for(size_t i=0;i<n;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    memcpy(out,s,n);out[n]=0;return true;
}
static char *view_copy(vr_db_result *r,size_t *length){
    const char *s=vr_db_result_value(r,0,1,length);
    if(!s||!*length||*length>VIEW_CAP)return NULL;
    char *copy=malloc(*length+1U);if(copy){memcpy(copy,s,*length);copy[*length]=0;}return copy;
}
static unsigned read_current(rag_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_rag_settings_v2_request *req,
    bool after_write,char **response,size_t *length,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;size_t n=0;unsigned status=500U;
    if(!alive(o,db,cfg,req)||!begin(db,o,&tx,true,e)||!vr_db_transaction_query(tx,view_sql,1,(const char *const[]){"{}"},&r,e))goto done;
    if(rows(r,3,0)&&!after_write){
        const char *empty="{\"section\":\"rag\",\"key\":\"subtitle.rag\",\"version\":0,\"source\":\"default\",\"value\":{}}";
        n=strlen(empty);prepared=strdup(empty);
    }else if(rows(r,3,1)){
        int32_t v;char digest[65];
        if(!i32(r,&v)||!digest_copy(r,digest)){status=503U;goto done;}
        if(after_write&&(v!=o->attempted_version||strcmp(digest,o->expected_digest))){status=503U;goto done;}
        prepared=view_copy(r,&n);
    }else{status=503U;goto done;}
    if(!prepared||!alive(o,db,cfg,req)||!identity(tx,o,e))goto done;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed){o->tainted=true;goto done;}
    if(!alive(o,db,cfg,req)){status=503U;goto done;}
    *response=prepared;*length=n;prepared=NULL;status=200U;
done:
    free(prepared);vr_db_result_free(r);
    if(tx){vr_db_transaction_rollback(tx);o->tainted=true;}return status;
}
static unsigned patch_current(rag_owner *o,vr_db_pool *db,const vr_config *cfg,const vr_rag_settings_v2_request *req,
    vr_rag_settings_v2_result *out,vr_error *e){
    int32_t expected=0,actual=0;char *patch=NULL;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;unsigned status;
    status=decode(req->body,req->body_len,&expected,&patch);if(status!=200U)return status;
    status=500U;
    if(!alive(o,db,cfg,req)||!begin(db,o,&tx,false,e)||
       !cmd(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.rag',0))",0,NULL,e)||
       !vr_db_transaction_query(tx,lock_sql,1,(const char *const[]){patch},&r,e))goto done;
    bool existed=rows(r,3,1);
    if(!existed&&!rows(r,3,0))goto done;
    if(existed&&!i32(r,&actual))goto done;
    if(actual!=expected||expected==INT32_MAX){status=409U;goto done;}
    if(existed){
        if(vr_db_result_is_null(r,0,1)||!digest_copy(r,o->expected_digest)){status=503U;goto done;}
    }else{
        vr_db_result_free(r);r=NULL;
        if(!vr_db_transaction_query(tx,"SELECT NULL::text,NULL::text,encode(sha256(convert_to(($1::jsonb)::text,'UTF8')),'hex')",
            1,(const char *const[]){patch},&r,e)||!rows(r,3,1)||!digest_copy(r,o->expected_digest))goto done;
    }
    vr_db_result_free(r);r=NULL;
    char old_version[16];snprintf(old_version,sizeof(old_version),"%" PRId32,actual);
    if(!alive(o,db,cfg,req)||!identity(tx,o,e))goto done;
    o->attempted_version=actual+1;o->attempt_active=true;out->mutation_attempted=true;
    unsigned long affected=0;
    bool changed=existed?vr_db_transaction_query(tx,
        "UPDATE app_settings SET value_json=value_json||$1::jsonb,version=version+1,updated_at=now() WHERE key='subtitle.rag' AND version=$2::int",
        2,(const char *const[]){patch,old_version},&r,e):
        vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.rag',$1::jsonb,1) ON CONFLICT(key) DO NOTHING",
        1,(const char *const[]){patch},&r,e);
    if(!changed||!vr_db_result_affected_rows(r,&affected)||affected!=1UL)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,view_sql,1,(const char *const[]){"{}"},&r,e)||!rows(r,3,1)||
       !i32(r,&actual)||actual!=o->attempted_version||vr_db_result_is_null(r,0,1)||!cell(r,0,2,o->expected_digest)||
       !alive(o,db,cfg,req)||!identity(tx,o,e))goto done;
    vr_db_result_free(r);r=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed){o->tainted=true;out->ownership_uncertain=true;goto done;}
    out->commit_confirmed=true;
    status=read_current(o,db,cfg,req,true,&out->response,&out->length,e);
    if(status==200U)o->attempt_active=false;
    else o->tainted=true;
done:
    vr_db_result_free(r);free(patch);
    if(tx){vr_db_transaction_rollback(tx);if(out->mutation_attempted){o->tainted=true;out->ownership_uncertain=true;}}
    return out->ownership_uncertain?501U:status;
}
#endif
void vr_rag_settings_v2_dispatch(vr_db_pool *db,const vr_config *cfg,vr_rag_settings_v2_request *req,
    vr_rag_settings_v2_result *out,vr_error *e){
    if(!out||out->status||out->response||out->length||out->mutation_attempted||out->commit_confirmed||out->ownership_uncertain)return;
    out->status=501U;
    if(!authority_available())return;
#if defined(VR_WITH_RAG_SETTINGS_V2_DRAFT) && VR_WITH_RAG_SETTINGS_V2_DRAFT == 1
    if(!req)return;rag_owner *o=req->owner;
    static const char target[]="/api/v2/settings/rag";
    if(!alive(o,db,cfg,req)||o->attempt_active||!req->raw_exact||!req->protected_authenticated||!req->body_complete||
       !req->target||req->target_len!=sizeof(target)-1U||memcmp(req->target,target,sizeof(target)-1U)||!req->method||req->method_len!=3U)return;
    bool get=!memcmp(req->method,"GET",3U),put=!memcmp(req->method,"PUT",3U);
    if(!get&&!put)return;
    bool unused=false;if(!atomic_compare_exchange_strong(&req->consumed,&unused,true))return;
    if(get){if(req->body_len)return;out->status=read_current(o,db,cfg,req,false,&out->response,&out->length,e);}
    else{if(!req->json_mime){out->status=415U;return;}if(req->body_len>BODY_CAP){out->status=413U;return;}
        out->status=patch_current(o,db,cfg,req,out,e);}
#else
    (void)db;(void)cfg;(void)req;(void)e;
#endif
}
