#include "videoroll/v2_rag_catalog_draft.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RESPONSE_CAP (8U*1024U*1024U)
/* These are the Rust-scoped compatibility views from migration32, not
 * V1 subtitle knowledge rows or a second corpus. SQL field order and casts
 * follow KnowledgeItem and AgentRun's actual serde shape. Use json for
 * typed float4 textual projection rather than letting jsonb coerce spelling. */
#define UTC_US(f) "to_char(" f " AT TIME ZONE 'UTC','US')"
#define UTC(f) "(to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')|| CASE WHEN " UTC_US(f) "='000000' THEN '' WHEN right(" UTC_US(f) ",3)='000' THEN '.'||left(" UTC_US(f) ",3) ELSE '.'||" UTC_US(f) " END||'Z')"
#define DATE_INVALID(f) "(NOT isfinite(" f ") OR extract(year FROM " f " AT TIME ZONE 'UTC')>262142)"
#define DATE_HELD(f) "(extract(year FROM " f " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999)"
/* Conservative Value qualification identical to existing event read lane.
 * Distinguish impossible serde numeric from an unqualified bounded value. */
#define VALUE_INVALID(f) "jsonb_path_exists(" f ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
#define VALUE_HELD(f) "(octet_length(" f "::text)>524288 OR jsonb_path_exists(" f ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR EXISTS(SELECT 1 FROM jsonb_path_query(" f ",'strict $.** ? (@.type() == \"number\")') n(v)" \
    " WHERE NOT CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$' THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric" \
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"
#define KNOWLEDGE_QUALIFIED \
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR collection IS NULL OR scope IS NULL OR kind IS NULL OR title IS NULL OR content IS NULL" \
    " OR language IS NULL OR keywords IS NULL OR confidence IS NULL OR created_at IS NULL OR updated_at IS NULL" \
    " OR " DATE_INVALID("created_at") " OR " DATE_INVALID("updated_at") " OR " DATE_INVALID("retain_until") \
    " OR " VALUE_INVALID("keywords") " OR " VALUE_INVALID("embedding") " THEN 2" \
    " WHEN " DATE_HELD("created_at") " OR " DATE_HELD("updated_at") " OR " DATE_HELD("retain_until") \
    " OR " VALUE_HELD("keywords") " OR " VALUE_HELD("embedding") \
    " OR octet_length(title)>262144 OR octet_length(content)>524288 OR octet_length(source_ref)>262144" \
    " OR current_setting('extra_float_digits')::int<1 THEN 1 ELSE 0 END AS severity FROM selected)," \
    " projected AS MATERIALIZED (SELECT created_at,severity,CASE WHEN severity=0 THEN json_build_object(" \
    " 'id',id,'collection',collection,'scope',scope,'task_id',task_id,'kind',kind,'source_ref',source_ref,'title',title,'content',content," \
    " 'language',language,'keywords',keywords,'embedding',embedding,'embedding_model',embedding_model," \
    " 'confidence',CASE WHEN confidence::text IN ('NaN','Infinity','-Infinity') THEN 'null'::json" \
    " WHEN confidence::text ~ '^-?[0-9]+$' THEN (confidence::text||'.0')::json ELSE confidence::text::json END," \
    " 'retain_until'," UTC("retain_until") ",'created_at'," UTC("created_at") ",'updated_at'," UTC("updated_at") ") END AS data FROM qualified)," \
    " bounds AS (SELECT count(*) n,COALESCE(max(severity),0) severity,COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 bytes FROM projected)"
static const char list_sql[]=
    "WITH selected AS MATERIALIZED (SELECT * FROM vr2_knowledge_items WHERE collection=$1"
    " AND (scope='global' OR task_id=$2::uuid) AND (retain_until IS NULL OR retain_until>now())"
    " ORDER BY created_at DESC LIMIT $3::bigint),"
    KNOWLEDGE_QUALIFIED
    " SELECT n::text,severity::text,CASE WHEN severity=0 AND bytes<=8388608 THEN"
    " (SELECT COALESCE(json_agg(data ORDER BY created_at DESC),'[]'::json)::text FROM projected) END FROM bounds";
static const char get_sql[]=
    "WITH selected AS MATERIALIZED (SELECT * FROM vr2_knowledge_items WHERE id=$1::uuid),"
    KNOWLEDGE_QUALIFIED
    " SELECT n::text,severity::text,CASE WHEN n=1 AND severity=0 AND bytes<=8388608 THEN"
    " (SELECT data::text FROM projected) END FROM bounds";
static const char agents_sql[]=
    "WITH selected AS MATERIALIZED (SELECT id,workflow_id,task_id,stage,state,plan,evidence,result,error,attempts,token_budget,started_at,finished_at,created_at"
    " FROM vr2_rag_agent_runs WHERE workflow_id=$1::uuid ORDER BY created_at LIMIT 513),"
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR workflow_id IS NULL OR task_id IS NULL OR stage IS NULL OR state IS NULL"
    " OR plan IS NULL OR evidence IS NULL OR result IS NULL OR attempts IS NULL OR token_budget IS NULL"
    " OR " DATE_INVALID("started_at") " OR " DATE_INVALID("finished_at")
    " OR " VALUE_INVALID("plan") " OR " VALUE_INVALID("evidence") " OR " VALUE_INVALID("result") " THEN 2"
    " WHEN " DATE_HELD("started_at") " OR " DATE_HELD("finished_at")
    " OR " VALUE_HELD("plan") " OR " VALUE_HELD("evidence") " OR " VALUE_HELD("result")
    " OR octet_length(error)>262144 THEN 1 ELSE 0 END AS severity FROM selected),"
    " projected AS MATERIALIZED (SELECT created_at,severity,CASE WHEN severity=0 THEN json_build_object("
    " 'id',id,'workflow_id',workflow_id,'task_id',task_id,'stage',stage,'state',state,'plan',plan,'evidence',evidence,'result',result,"
    " 'error',error,'attempts',attempts,'token_budget',token_budget,'started_at'," UTC("started_at") ",'finished_at'," UTC("finished_at") ") END data FROM qualified),"
    " bounds AS (SELECT count(*) n,COALESCE(max(severity),0) severity,COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 bytes FROM projected)"
    " SELECT n::text,severity::text,CASE WHEN n<=512 AND severity=0 AND bytes<=8388608 THEN"
    " (SELECT COALESCE(json_agg(data ORDER BY created_at),'[]'::json)::text FROM projected) END FROM bounds";

typedef enum {RAG_LIST,RAG_GET,RAG_AGENTS,RAG_DELETE} catalog_operation;
struct vr_v2_rag_catalog_owner {
    vr_db_pool *db;
    catalog_operation operation;
    /* All fields are immutable and owner lifetime retained until confirmed
     * handoff/reconciliation. Exact canonical typed id from qualified ingress. */
    char id[37];
    bool has_collection,has_task,has_limit;
    char collection[4097];size_t collection_len;
    char task[37];int64_t limit;
    /* Private synthetic DB attestation; no native owner/marker mint exists. */
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted,delete_acknowledged; /* initialize false at future mint */
};
/* No authenticated raw ingress minted this owner. Not a compile flag or
 * caller boolean. Hard false before access, including read-only routes. */
static bool authority(const vr_v2_rag_catalog_owner *o){(void)o;return false;}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char s[37]){
    if(!s||s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool valid_operation(catalog_operation op){
    switch(op){case RAG_LIST:case RAG_GET:case RAG_AGENTS:case RAG_DELETE:return true;default:return false;}
}
static bool empty(const vr_v2_rag_result *r){return r&&r->state==VR_V2_RAG_HELD&&!r->status&&!r->body&&!r->length;}
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool digits(const char *p,size_t cap){
    const char *end=memchr(p,0,cap);if(!end||end==p)return false;
    for(const char *q=p;q<end;q++)if(*q<'0'||*q>'9')return false;
    return true;
}
static bool lower_hex(const char marker[65]){
    if(marker[64])return false;
    for(size_t i=0;i<64;i++)if(!marker[i]||!strchr("0123456789abcdef",marker[i]))return false;
    return true;
}
static bool private_name(const char name[64]){
    const char *end=memchr(name,0,64);if(!end||end-name<=8||memcmp(name,"vr_b211_",8))return false;
    for(const char *q=name;q<end;q++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*q))return false;
    return true;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *error){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,error);vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,bool readonly,vr_error *error){
    if(!vr_db_transaction_begin(db,tx,error))return false;
    return (!readonly||command(*tx,"SET TRANSACTION READ ONLY",error))&&
        command(*tx,"SET LOCAL statement_timeout='3s'",error)&&command(*tx,"SET LOCAL lock_timeout='250ms'",error);
}
/* Independent isolated-fixture identity inside every transaction.
 * Marker is a future externally provisioned random app_settings key/value.
 * Clear PG's activity snapshot before each sole-client recheck. No read or
 * write on any database with different system/role/marker/socket/client. */
static bool fence(vr_db_transaction *tx,const vr_v2_rag_catalog_owner *o,vr_db_pool *db,vr_error *e){
    if(!authority(o)||o->db!=db||atomic_load(&o->tainted))return false;
    if(!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_rag.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&shape(r,1,1);
    const char *proof=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=proof&&!strcmp(proof,"t");
    vr_db_result_free(r);return ok;
}
static bool commit(vr_v2_rag_catalog_owner *o,vr_db_transaction **tx,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;
    if(!ok)atomic_store(&o->tainted,true);
    return ok;
}
static void rollback(vr_v2_rag_catalog_owner *o,vr_db_transaction *tx){
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
}
static void not_found(vr_v2_rag_result *out,vr_error *e){
    out->state=VR_V2_RAG_NOT_FOUND;out->status=404;
    vr_error_set(e,VR_ERROR_NOT_FOUND,"knowledge item not found");
}
static bool read_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *error){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,missing=false;
    char *copy=NULL;size_t length=0;
    if(!begin(db,&tx,true,error)||!alive(cancelled)||!fence(tx,o,db,error))goto done;
    if(o->operation==RAG_LIST){
        int64_t requested=o->has_limit?o->limit:50;requested=requested<1?1:requested>200?200:requested;
        char limit[16];snprintf(limit,sizeof(limit),"%" PRId64,requested);
        const char *p[]={o->has_collection?o->collection:"translation",o->has_task?o->task:NULL,limit};
        if(!vr_db_transaction_query(tx,list_sql,3,p,&r,error))goto done;
    }else if(!vr_db_transaction_query(tx,o->operation==RAG_GET?get_sql:agents_sql,1,
        (const char *const[]){o->id},&r,error))goto done;
    if(!shape(r,1,3))goto done;
    const char *n=vr_db_result_value(r,0,0,NULL),*severity=vr_db_result_value(r,0,1,NULL);
    if(!n||!severity)goto done;
    if(!strcmp(severity,"2")){vr_error_set(error,VR_ERROR_INTERNAL,"invalid native RAG typed data");goto done;}
    if(strcmp(severity,"0")){vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG data outside qualified bounds");goto done;}
    if(o->operation==RAG_GET&&!strcmp(n,"0"))missing=true;
    else{
        if(o->operation==RAG_GET&&strcmp(n,"1"))goto done;
        const char *raw=vr_db_result_value(r,0,2,&length);
        if(!raw||!length||length>RESPONSE_CAP||memchr(raw,0,length))goto done;
        copy=malloc(length+1);if(!copy)goto done;memcpy(copy,raw,length);copy[length]=0;
    }
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    ok=commit(o,&tx,error);
    if(ok&&alive(cancelled)&&authority(o)&&o->db==db){
        if(missing)not_found(out,error);
        else{out->state=VR_V2_RAG_READ;out->status=200;out->body=copy;out->length=length;copy=NULL;}
    }else ok=false;
done:
    vr_db_result_free(r);rollback(o,tx);free(copy);
    return ok;
}
static bool delete_catalog(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *out,vr_error *error){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool attempted=false,ok=false,absent=false;
    const char *p[]={o->id};unsigned long count=0;
    if(!begin(db,&tx,false,error)||!alive(cancelled)||!fence(tx,o,db,error)||
       !vr_db_transaction_query(tx,"SELECT id FROM vr2_knowledge_items WHERE id=$1::uuid FOR UPDATE",1,p,&r,error)||
       vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_columns(r)!=1||vr_db_result_rows(r)>1)goto done;
    absent=vr_db_result_rows(r)==0;vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    if(absent){
        ok=commit(o,&tx,error);
        if(ok&&alive(cancelled)&&authority(o)&&o->db==db){not_found(out,error);return true;}
        ok=false;goto done;
    }
    /* Check same exact physical native owner under the view's row lock
     * before applying DELETE. No row outside the original native view may
     * be mutated. Physical readback is only the same exact UUID. */
    if(!vr_db_transaction_query(tx,"SELECT id FROM translation_knowledge_items WHERE id=$1::uuid"
        " AND created_by='rust-v2' AND native_scope IS NOT NULL FOR UPDATE",1,p,&r,error)||!shape(r,1,1))goto done;
    const char *physical=vr_db_result_value(r,0,0,NULL);if(!physical||strcmp(physical,o->id))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    attempted=true;
    if(!vr_db_transaction_query(tx,"DELETE FROM vr2_knowledge_items WHERE id=$1::uuid",1,p,&r,error)||
       !vr_db_result_affected_rows(r,&count)||count!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,
        "SELECT NOT EXISTS(SELECT 1 FROM vr2_knowledge_items WHERE id=$1::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM translation_knowledge_items WHERE id=$1::uuid)",1,p,&r,error)||!shape(r,1,1))goto done;
    const char *proof=vr_db_result_value(r,0,0,NULL);if(!proof||strcmp(proof,"t"))goto done;
    if(!alive(cancelled)||!fence(tx,o,db,error))goto done;
    ok=commit(o,&tx,error);
    if(ok){
        atomic_store(&o->delete_acknowledged,true);
        if(alive(cancelled)&&authority(o)&&o->db==db){out->state=VR_V2_RAG_DELETED;out->status=204;}
        else{out->state=VR_V2_RAG_DELETE_ACK_HELD;ok=false;}
    }
done:
    vr_db_result_free(r);rollback(o,tx);
    /* Void rollback is not proof of no effect. Even suppressed/zero write
     * after an eligible lock is unknown, never translate it into 404.
     * Acknowledged commit remains confirmed evidence even on late revoke. */
    if(!ok&&attempted&&!atomic_load(&o->delete_acknowledged))out->state=VR_V2_RAG_DELETE_UNKNOWN;
    return ok;
}
bool vr_v2_rag_catalog_run(vr_v2_rag_catalog_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_rag_result *result,vr_error *error){
    if(!authority(o)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG owner not qualified");return false;}
    if(!o||!db||db!=o->db||!empty(result)||!error||!alive(cancelled)||!valid_operation(o->operation)||
       atomic_load(&o->tainted)||atomic_load(&o->delete_acknowledged)||!private_name(o->database)||!private_name(o->role)||
       !digits(o->system_id,sizeof(o->system_id))||!lower_hex(o->marker)||
       (o->operation==RAG_LIST?
        ((o->has_collection&&(o->collection_len>4096||o->collection[o->collection_len]!=0||
            memchr(o->collection,0,o->collection_len)))||(o->has_task&&!uuid(o->task))):
        !uuid(o->id))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native RAG request owner");return false;
    }
    bool unused=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&unused,true)){
        vr_error_set(error,VR_ERROR_CONFLICT,"native RAG request owner already consumed");return false;
    }
    bool ok=o->operation==RAG_DELETE?delete_catalog(o,db,cancelled,result,error):read_catalog(o,db,cancelled,result,error);
    if(!ok&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"native RAG catalog held");
    return ok;
}
