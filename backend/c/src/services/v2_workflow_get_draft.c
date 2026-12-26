#include "videoroll/v2_workflow_get_draft.h"
#include "videoroll/json.h"
#include "workflow_native_read_sql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAX_BODY (4U*1024U*1024U)
typedef enum {TASK_WORKFLOWS,WORKFLOW_DETAIL,WORKFLOW_JOBS,WORKFLOW_EVENTS} operation;
struct vr_v2_workflow_get_owner {
    vr_db_pool *db;const atomic_bool *cancel;
    operation op;
    /* A future independent authenticated ingress owner binds both decoded
     * canonical UUID and exact literal raw method/target. Other Axum UUID
     * forms, encoded paths, queries and raw transport are still held. */
    char id[37],method[4],target[128];size_t target_length;
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted;
};
static bool authority(const vr_v2_workflow_get_owner *o){(void)o;return false;}
static bool current(const vr_v2_workflow_get_owner *o,vr_db_pool *db,const atomic_bool *cancel){
    return authority(o)&&o&&db&&db==o->db&&cancel&&cancel==o->cancel&&!atomic_load(cancel)&&!atomic_load(&o->tainted);
}
static bool uuid(const char s[37]){
    if(s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool name(const char s[64]){
    const char *end=memchr(s,0,64);if(!end||end-s<=8||memcmp(s,"vr_b254_",8))return false;
    for(const char *p=s;p<end;p++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*p))return false;
    return true;
}
static bool digits(const char *s,size_t cap){
    const char *end=memchr(s,0,cap);if(!end||end==s)return false;
    for(const char *p=s;p<end;p++)if(*p<'0'||*p>'9')return false;
    return true;
}
static bool marker(const char s[65]){
    if(s[64])return false;
    for(size_t i=0;i<64;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool target(const vr_v2_workflow_get_owner *o){
    if(memcmp(o->method,"GET",4)||!uuid(o->id)||o->target_length>=sizeof(o->target)||
       o->target[o->target_length]||memchr(o->target,0,o->target_length))return false;
    const char *pattern=NULL;
    switch(o->op){
    case TASK_WORKFLOWS:pattern="/api/v2/tasks/%s/workflows";break;
    case WORKFLOW_DETAIL:pattern="/api/v2/workflows/%s";break;
    case WORKFLOW_JOBS:pattern="/api/v2/workflows/%s/jobs";break;
    case WORKFLOW_EVENTS:pattern="/api/v2/workflows/%s/events";break;
    default:return false;
    }
    char expected[128];int n=snprintf(expected,sizeof(expected),pattern,o->id);
    return n>0&&(size_t)n<sizeof(expected)&&(size_t)n==o->target_length&&!memcmp(expected,o->target,(size_t)n);
}
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);vr_db_result_free(r);return ok;
}
static bool fence(vr_db_transaction *tx,const vr_v2_workflow_get_owner *o,vr_db_pool *db,const atomic_bool *cancel,vr_error *e){
    if(!current(o,db,cancel)||!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_workflow_get.%s",o->marker);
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
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");vr_db_result_free(r);return ok;
}
/* Preserve exact original projection ordering/typed fields from the three
 * existing read cores. No added parent lookup:
 * Database::workflows, Scheduler::jobs and Database::job_events return []
 * when no rows; only Scheduler::workflow reports a missing UUID. */
bool vr_v2_workflow_get(vr_v2_workflow_get_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_workflow_get_result *out,vr_error *e){
    if(!current(o,db,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow read owner not qualified");return false;
    }
    if(!out||out->state!=VR_V2_WORKFLOW_GET_HELD||out->status||out->length||out->body||!e||
       !target(o)||!name(o->database)||!name(o->role)||!digits(o->system_id,sizeof(o->system_id))||!marker(o->marker))return false;
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return false;
    char jobs[8192];const char *sql=NULL;size_t cols=2;
    switch(o->op){
    case TASK_WORKFLOWS:sql=vr_workflow_list_projection_sql();cols=3;break;
    case WORKFLOW_DETAIL:sql=vr_workflow_detail_projection_sql();cols=3;break;
    case WORKFLOW_JOBS:if(vr_workflow_jobs_projection_sql(jobs,sizeof(jobs)))sql=jobs;break;
    case WORKFLOW_EVENTS:sql=vr_workflow_event_projection_sql();break;
    default:return false;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_json_document *doc=NULL;
    char *body=NULL;size_t length=0;bool missing=false,ok=false;
    if(!sql||!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET TRANSACTION READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||!command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !fence(tx,o,db,cancel,e)||!vr_db_transaction_query(tx,sql,1,(const char *const[]){o->id},&r,e)||
       !shape(r,1,cols))goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL);
    if(!severity||strcmp(severity,"0"))goto done;
    const char *count=NULL;
    if(cols==3){
        count=vr_db_result_value(r,0,1,NULL);if(!count)goto done;
        if(o->op==WORKFLOW_DETAIL){
            if(!strcmp(count,"0"))missing=true;
            else if(strcmp(count,"1"))goto done;
        }
    }
    if(!missing){
        const char *raw=vr_db_result_value(r,0,cols-1,&length);
        if(!raw||length<2||length>MAX_BODY||memchr(raw,0,length)||!vr_json_parse(raw,length,MAX_BODY,&doc,e))goto done;
        vr_json_value root=vr_json_root_value(doc);
        if(o->op==WORKFLOW_DETAIL){if(!vr_json_value_is_object(doc,root))goto done;}
        else{
            if(!vr_json_value_is_array(doc,root))goto done;
            size_t n=vr_json_value_size(doc,root);if(n>500)goto done;
            if(count){char text[16];int written=snprintf(text,sizeof(text),"%zu",n);
                if(written<=0||(size_t)written>=sizeof(text)||strcmp(text,count))goto done;}
        }
        /* Keep prior exact typed projection, not a second builder.
         * JSONB field order, serde numeric spelling and raw extractor
         * differential evidence remain unqualified. */
        body=malloc(length+1);if(!body)goto done;memcpy(body,raw,length);body[length]=0;
    }
    if(!fence(tx,o,db,cancel,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){atomic_store(&o->tainted,true);goto done;}
    if(!current(o,db,cancel)){ok=false;goto done;}
    if(missing){
        vr_error_set(e,VR_ERROR_NOT_FOUND,"workflow %s",o->id);
        out->state=VR_V2_WORKFLOW_GET_NOT_FOUND;out->status=404;
    }else{
        vr_error_clear(e);out->state=VR_V2_WORKFLOW_GET_READ;out->status=200;
        out->body=body;out->length=length;body=NULL;
    }
done:
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
    free(body);vr_json_document_free(doc);vr_db_result_free(r);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow read held");
    return ok;
}
