#include "videoroll/v2_render_workers_draft.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_WORKERS 100U
#define MAX_BODY (8U * 1024U * 1024U)
#define MAX_ROW (2U * 1024U * 1024U)
#define UTC_US(f) "to_char(" f " AT TIME ZONE 'UTC','US')"
#define UTC(f) "(to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN " UTC_US(f) "='000000' THEN '' WHEN right(" UTC_US(f) ",3)='000' THEN '.'||left(" UTC_US(f) ",3) ELSE '.'||" UTC_US(f) " END||'Z')"
#define VALUE_INVALID(f) "jsonb_path_exists(" f ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
#define VALUE_HELD(f) "(octet_length(" f "::text)>262144 OR jsonb_path_exists(" f ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR EXISTS(SELECT 1 FROM jsonb_path_query(" f ",'strict $.** ? (@.type() == \"number\")') n(v)" \
    " WHERE NOT CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$' THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric" \
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"

/* Rust admin_workers first captures ids and then read_worker individually.
 * No status/enable filter or tie-breaker, no shared V1 renderer registry,
 * and no credential_hash in the projection. statement_timestamp() models
 * the original autocommit SELECT's now() within a private read-only TX. */
static const char ids_sql[] =
    "SELECT id FROM vr2_render_workers ORDER BY last_seen_at DESC LIMIT 100";
static const char row_sql[] =
    "WITH picked AS MATERIALIZED (SELECT w.id,w.worker_key,w.name,w.platform,w.architecture,"
    "w.version,w.protocol_version,w.render_spec_versions,w.capabilities,w.resources,w.labels,"
    "w.status,w.enabled,w.draining,w.max_concurrency,w.last_seen_at,"
    "(SELECT count(*) FROM vr2_render_executions e WHERE e.worker_id=w.id"
    " AND e.state IN ('running','uploading','canceled','paused')"
    " AND e.lease_until>statement_timestamp())::bigint AS active_jobs"
    " FROM vr2_render_workers w WHERE w.id=$1::uuid),"
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR worker_key IS NULL"
    " OR name IS NULL OR platform IS NULL OR version IS NULL OR protocol_version IS NULL"
    " OR render_spec_versions IS NULL OR capabilities IS NULL OR resources IS NULL OR labels IS NULL"
    " OR status IS NULL OR enabled IS NULL OR draining IS NULL OR max_concurrency IS NULL"
    " OR last_seen_at IS NULL OR NOT isfinite(last_seen_at)"
    " OR " VALUE_INVALID("render_spec_versions") " OR " VALUE_INVALID("capabilities")
    " OR " VALUE_INVALID("resources") " OR " VALUE_INVALID("labels") " THEN 2"
    " WHEN extract(year FROM last_seen_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999"
    " OR " VALUE_HELD("render_spec_versions") " OR " VALUE_HELD("capabilities")
    " OR " VALUE_HELD("resources") " OR " VALUE_HELD("labels")
    " OR octet_length(status)>262144 THEN 1 ELSE 0 END AS severity FROM picked)"
    " SELECT severity::text,CASE WHEN severity=0 THEN json_build_object("
    " 'id',id,'worker_key',worker_key,'name',name,'platform',platform,'architecture',architecture,"
    " 'version',version,'protocol_version',protocol_version,'render_spec_versions',render_spec_versions,"
    " 'capabilities',capabilities,'resources',resources,'labels',labels,'status',status,"
    " 'enabled',enabled,'draining',draining,'max_concurrency',max_concurrency,"
    " 'active_jobs',active_jobs,'last_seen_at'," UTC("last_seen_at") ")::text END FROM qualified";

struct vr_v2_render_workers_owner {
    vr_db_pool *db;
    char database[64], role[64], system_id[21], marker[65];
    atomic_bool consumed, tainted;
};
/* TU-private owner, no ingress mint, no build flag. Always denies before DB. */
static bool authority(const vr_v2_render_workers_owner *o){(void)o;return false;}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool shape(const vr_db_result *r,size_t cols,size_t max_rows){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&
        vr_db_result_columns(r)==cols&&vr_db_result_rows(r)<=max_rows;
}
static bool uuid(const char *s,size_t len){
    if(!s||len!=36)return false;
    for(size_t i=0;i<len;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool private_name(const char name[64]){
    const char *end=memchr(name,0,64);
    if(!end||end-name<=8||memcmp(name,"vr_b219_",8))return false;
    for(const char *p=name;p<end;p++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*p))return false;
    return true;
}
static bool digits(const char *s,size_t cap){
    const char *end=memchr(s,0,cap);if(!end||end==s)return false;
    for(const char *p=s;p<end;p++)if(*p<'0'||*p>'9')return false;
    return true;
}
static bool hex64(const char s[65]){
    if(s[64])return false;
    for(size_t i=0;i<64;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool fence(vr_db_transaction *tx,vr_v2_render_workers_owner *o,vr_db_pool *db,
    const atomic_bool *cancelled,vr_error *e){
    if(!authority(o)||o->db!=db||atomic_load(&o->tainted)||!alive(cancelled))return false;
    if(!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];
    int n=snprintf(key,sizeof(key),"fixture.v2_render_workers.%s",o->marker);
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
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&
        shape(r,1,1)&&vr_db_result_rows(r)==1;
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");
    vr_db_result_free(r);return ok;
}
bool vr_v2_render_workers_read(vr_v2_render_workers_owner *o,vr_db_pool *db,
    const atomic_bool *cancelled,vr_v2_render_workers_result *out,vr_error *e){
    if(!authority(o)){if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render workers owner not qualified");return false;}
    if(!e||!o||!db||db!=o->db||!out||out->status||out->body||out->length||!alive(cancelled)||
       atomic_load(&o->tainted)||!private_name(o->database)||!private_name(o->role)||
       !digits(o->system_id,sizeof(o->system_id))||!hex64(o->marker)){
        if(e)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid native render workers owner");
        return false;
    }
    bool expected=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&expected,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"native render workers owner already consumed");return false;
    }
    vr_db_transaction *tx=NULL;vr_db_result *ids=NULL,*row=NULL;
    char *body=NULL;size_t used=0;bool ok=false,missing=false;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET TRANSACTION ISOLATION LEVEL READ COMMITTED READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !fence(tx,o,db,cancelled,e)||!vr_db_transaction_query(tx,ids_sql,0,NULL,&ids,e)||
       !shape(ids,1,MAX_WORKERS))goto done;
    body=malloc(MAX_BODY+1U);
    if(!body){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native render worker list allocation failed");goto done;}
    body[used++]='[';
    for(size_t i=0;i<vr_db_result_rows(ids);i++){
        size_t id_len=0;
        const char *id=vr_db_result_value(ids,i,0,&id_len);
        if(!uuid(id,id_len)||id[id_len]||!fence(tx,o,db,cancelled,e)||
           !vr_db_transaction_query(tx,row_sql,1,(const char *const[]){id},&row,e)||!shape(row,2,1))goto done;
        if(!vr_db_result_rows(row)){missing=true;break;}
        const char *sev=vr_db_result_value(row,0,0,NULL);
        if(!sev)goto done;
        if(strcmp(sev,"0")){
            vr_error_set(e,!strcmp(sev,"2")?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,
                "native render worker data outside qualified typed bounds");goto done;
        }
        size_t len=0;const char *raw=vr_db_result_value(row,0,1,&len);
        if(!raw||len<2||len>MAX_ROW||raw[0]!='{'||raw[len-1]!='}'||
           memchr(raw,0,len)||used>MAX_BODY-2||len>MAX_BODY-used-2){
            vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render worker list outside response bounds");goto done;
        }
        if(i)body[used++]=',';
        memcpy(body+used,raw,len);used+=len;
        vr_db_result_free(row);row=NULL;
    }
    body[used++]=']';body[used]=0;
    if(!fence(tx,o,db,cancelled,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){atomic_store(&o->tainted,true);goto done;}
    if(!authority(o)||!alive(cancelled)||o->db!=db){ok=false;goto done;}
    if(missing){
        out->status=404;vr_error_set(e,VR_ERROR_NOT_FOUND,"render worker not found");
    }else{
        out->status=200;out->body=body;out->length=used;body=NULL;
    }
done:
    vr_db_result_free(row);vr_db_result_free(ids);free(body);
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native render worker listing held");
    return ok;
}
