#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_native.h"
#include "videoroll/terminal_pending.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include <stdlib.h>
#include <string.h>

static bool uuid_text(const char *text,size_t n,char output[37]) {
    static const char hex[]="0123456789abcdef";unsigned char bytes[16];
    if(!vr_agent_uuid_parse(text,n,bytes))return false;
    size_t at=0;
    for(size_t i=0;i<16;i++){
        if(i==4U||i==6U||i==8U||i==10U)output[at++]='-';
        output[at++]=hex[bytes[i]>>4U];output[at++]=hex[bytes[i]&15U];
    }
    output[at]='\0';return true;
}
bool vr_terminal_native_key_task(const char *key,size_t length,char task[37]) {
    static const char *const kinds[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    if(!task)return false;
    task[0]='\0';
    if(length<4U||!vr_storage_key_valid(key,length)||memcmp(key,"v2/",3U))return false;
    const char *slash=memchr(key+3U,'/',length-3U);
    if(!slash)return false;
    size_t kind_len=(size_t)(slash-key-3);bool known=false;
    for(size_t i=0;i<sizeof(kinds)/sizeof(*kinds);i++)
        if(strlen(kinds[i])==kind_len&&!memcmp(key+3U,kinds[i],kind_len))known=true;
    if(!known)return false;
    size_t rest=length-(size_t)(slash-key)-1U;
    const char *end=memchr(slash+1U,'/',rest);
    return uuid_text(slash+1U,end?(size_t)(end-slash-1):rest,task);
}

/* Exact manual_native_delete SQL before path resolution. */
static const char object_sql[]=
    "SELECT EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=$1 AND o.state='live'"
    " AND (o.manual_hold_until IS NULL OR o.manual_hold_until<=now())"
    " AND NOT EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=$1"
    " AND NOT ((r.owner_type='task' AND r.owner_id=$2::uuid) OR"
    " (r.owner_type='workflow' AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=r.owner_id"
    " AND w.task_id=$2::uuid AND w.state IN ('succeeded','failed','canceled')))))"
    " AND NOT EXISTS(SELECT 1 FROM assets a WHERE a.storage_key=$1 AND a.task_id<>$2::uuid)"
    " AND NOT EXISTS(SELECT 1 FROM subtitles s WHERE s.storage_key=$1 AND s.task_id<>$2::uuid))";

/* Same Rust receipt, key/mode, settled job/flow and UPDATE predicate but
 * evaluated entirely as a bounded read-only SQL snapshot, no actual UPDATE.
 * jsonb equality compares canonical UUID strings exactly; do not accept
 * alternative UUID spellings from a fabricated receipt. */
static const char receipt_sql[]=
    "WITH attached AS (SELECT e.id,e.task_id,e.job_id,e.workflow_id,e.mode,e.runtime_engine,e.state,e.lease_until,e.finished_at,"
    " e.output_json,e.metrics,a.id AS asset_id,a.task_id AS asset_task,a.kind::text AS asset_kind,a.storage_key,"
    " jsonb_build_object('remote_execution_id',e.id,'asset_id',a.id,'storage_key',a.storage_key,'mode',e.mode,'remote_completed',true) AS expected"
    " FROM render_executions e JOIN assets a ON a.id=e.uploaded_asset_id WHERE a.storage_key=$1 LIMIT 1001),"
    " checked AS (SELECT COALESCE("
    " runtime_engine='rust-v2' AND state='completed' AND lease_until IS NULL AND finished_at IS NOT NULL"
    " AND task_id=$2::uuid AND asset_task=$2::uuid AND mode<>'noop'"
    " AND asset_kind=CASE WHEN mode='dub_burn_in' THEN 'video_dubbed' ELSE 'video_final' END"
    " AND (storage_key='v2/render/'||$2::uuid::text||'/remote-'||id::text||CASE WHEN mode='soft_sub' THEN '.mkv' ELSE '.mp4' END"
    " OR (mode='soft_sub' AND storage_key='v2/render/'||$2::uuid::text||'/remote-'||id::text||'.mp4'))"
    " AND job_id IS NOT NULL AND workflow_id IS NOT NULL AND output_json=expected AND jsonb_typeof(metrics)='object'"
    " AND EXISTS(SELECT 1 FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id"
    " WHERE j.id=attached.job_id AND j.task_id=$2::uuid AND j.workflow_id=attached.workflow_id AND j.runtime_engine='rust-v2'"
    " AND j.stage=CASE WHEN attached.mode='dub_burn_in' THEN 'dubbing' ELSE 'render' END"
    " AND j.external_ticket=attached.id::text AND j.status='succeeded' AND j.result_json=attached.expected"
    " AND j.lease_until IS NULL AND j.lease_owner IS NULL AND w.engine='rust-v2' AND w.task_id=$2::uuid"
    " AND w.state IN ('succeeded','failed','canceled')),false) AS valid FROM attached)"
    " SELECT count(*)>0, count(*)<=1000 AND COALESCE(bool_and(valid),true), count(*)=0 FROM checked";

static bool boolean(vr_db_result *r,size_t col,bool *v) {
    const char *s=vr_db_result_value(r,0U,col,NULL);
    if(!s||vr_db_result_rows(r)!=1U||(strcmp(s,"t")&&strcmp(s,"f")))return false;
    *v=s[0]=='t';return true;
}
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
bool vr_terminal_native_inspect(vr_db_pool *db,const char *task,const char *key,
                                const atomic_bool *cancelled,vr_terminal_native_report *report,vr_error *error) {
    if(!report)return false;
    memset(report,0,sizeof(*report));
    if(!db||!task||!key||!alive(cancelled))return false;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))return true;
    char owner[37],canonical[37];
    if(!uuid_text(task,strlen(task),canonical)||
       !vr_terminal_native_key_task(key,strlen(key),owner)||strcmp(canonical,owner))return true;
    report->namespace_matches=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool okay=false;
    const char *params[]={key,canonical};
    if(!vr_db_transaction_begin(db,&tx,error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT set_config('statement_timeout','1s',true),set_config('lock_timeout','250ms',true)",0,NULL,&r,error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND (status::text IN('published','failed') OR (status::text='canceled' AND stopped_status IS NULL)))",
        1,(const char *const[]){canonical},&r,error)||!boolean(r,0U,&report->parent_terminal))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!vr_terminal_task_busy_snapshot(tx,canonical,&report->parent_busy,error))goto done;
    if(!alive(cancelled)||!vr_db_transaction_query(tx,object_sql,2,params,&r,error)||!boolean(r,0U,&report->object_allowed))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!vr_db_transaction_query(tx,receipt_sql,2,params,&r,error)||
       !boolean(r,0U,&report->attached_receipts)||!boolean(r,1U,&report->full_receipt_snapshot)||!boolean(r,2U,&report->partial_receipt_snapshot))goto done;
    vr_db_result_free(r);r=NULL;
    if(!alive(cancelled)||!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM app_settings WHERE starts_with(key,'storage.pending_delete.') AND value_json->>'storage_key'=$1)",1,params,&r,error)||
       !boolean(r,0U,&report->pending_ledger))goto done;
    okay=alive(cancelled);
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!okay){
        memset(report,0,sizeof(*report));
        if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"native resource snapshot unavailable");
    }
    return okay;
}
