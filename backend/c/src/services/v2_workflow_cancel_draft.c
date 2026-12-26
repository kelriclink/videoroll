#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_workflow_cancel_draft.h"
#include "videoroll/v2_workflow_read.h"
#include "workflow_cancel_private.h"
#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RESPONSE_CAP (4U*1024U*1024U)
#define PROOF_SET_COUNT 7U
struct vr_v2_workflow_cancel_owner {
    vr_db_pool *db;
    const atomic_bool *cancel;
    pthread_t thread;
    pid_t pid;
    char workflow[37], database[64],role[64],system_id[32],marker[65];
    char task[37],original_state[65],event_id[37],predicted_risky[37],predicted_publish[37];
    char *expected[PROOF_SET_COUNT];
    bool protected_ingress,private_db,sole_client,tainted,attempt_active,commit_ack;
    atomic_bool consumed;
    vr_workflow_cancel_observation observation;
};
/* No owner mint or authoritative protected ingress. Even a caller with
 * access to the existing YouDub helper cannot authorize this entry. */
static bool authority(const vr_v2_workflow_cancel_owner *o){(void)o;return false;}
static bool uuid(const char *s){
    if(!s||strnlen(s,37U)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        bool sep=i==8U||i==13U||i==18U||i==23U;
        if(sep?s[i]!='-':!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool private_name(const char s[64]){
    size_t n=strnlen(s,64U);
    if(n<9U||n>=64U||memcmp(s,"vr_b227_",8U))return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",s[i]))return false;
    return true;
}
static bool bound(vr_v2_workflow_cancel_owner *o,vr_db_pool *db,const char *id,const atomic_bool *c){
    if(!authority(o)||!db||o->db!=db||!c||o->cancel!=c||atomic_load(c)||o->tainted||
       !o->protected_ingress||!o->private_db||!o->sole_client||o->pid!=getpid()||
       !pthread_equal(o->thread,pthread_self())||!uuid(id)||!uuid(o->workflow)||strcmp(id,o->workflow)||
       !private_name(o->database)||!private_name(o->role)||!o->system_id[0]||
       !memchr(o->system_id,0,sizeof(o->system_id))||strnlen(o->marker,sizeof(o->marker))!=64U)return false;
    for(size_t i=0;o->system_id[i];i++)if(!strchr("0123456789",o->system_id[i]))return false;
    for(size_t i=0;i<64U;i++)if(!strchr("0123456789abcdef",o->marker[i]))return false;
    return true;
}
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool copy(vr_db_result *r,size_t col,char *dst,size_t capacity){
    size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);
    if(!v||!n||n>=capacity||memchr(v,0,n))return false;
    memcpy(dst,v,n);dst[n]=0;return true;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;
    vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&shape(r,1,1);
    const char *v=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,vr_db_pool *db,const char *id,
    const atomic_bool *c,vr_error *e){
    if(!bound(o,db,id,c))return false;
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,"SELECT pg_stat_clear_snapshot()",0,NULL,&r,e)&&shape(r,1,1);
    vr_db_result_free(r);
    if(!ok)return false;
    return truth(tx,"SELECT current_database()=$1 AND current_user=$2 AND session_user=$2"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b227.synthetic.workflow_cancel' AND value_json=to_jsonb($4::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",4,
        (const char *const[]){o->database,o->role,o->system_id,o->marker},e)&&bound(o,db,id,c);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_v2_workflow_cancel_owner *o,const char *id,
    const atomic_bool *c,bool readonly,vr_error *e){
    return bound(o,db,id,c)&&vr_db_transaction_begin(db,tx,e)&&
        command(*tx,readonly?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",e)&&
        command(*tx,"SET LOCAL statement_timeout='3s'",e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",e)&&
        command(*tx,"SET LOCAL TIME ZONE 'UTC'",e)&&identity(*tx,o,db,id,c,e);
}
static bool commit(vr_db_transaction **tx,vr_v2_workflow_cancel_owner *o,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;if(!ok)o->tainted=true;return ok;
}
static void rollback(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o){
    if(tx){vr_db_transaction_rollback(tx);o->tainted=true;} /* void: never assert rollback ack */
}
static const char *event_kind(const vr_workflow_cancel_observation *a){
    if(a->risky&&!a->ordinary&&uuid(a->risky_job))return "workflow.cancel_publish_unknown";
    if(a->ordinary&&!a->risky)return "workflow.canceled";
    return NULL;
}
/* Shared mutation generates its original event UUID in SQL. Record that
 * exact ID before commit, never fabricate an event independently. */
static bool event_capture(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,vr_error *e){
    const char *kind=event_kind(&o->observation);if(!kind)return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT id::text FROM workflow_events WHERE workflow_id=$1::uuid"
        " AND kind=$2 AND job_id IS NOT DISTINCT FROM $3::uuid AND details='{}'::jsonb AND created_at=now()",
        3,(const char *const[]){o->workflow,kind,o->observation.risky?o->observation.risky_job:NULL},&r,e)&&
        shape(r,1,1)&&copy(r,0,o->event_id,sizeof(o->event_id))&&uuid(o->event_id);
    vr_db_result_free(r);return ok;
}
/* Bounded digest-only exact preimage of affected and unaffected rows.
 * Compute expected row JSON with the original updates' values before the
 * helper; verify identical membership and row digests after it, without
 * depending on a now-canceled job still satisfying the awaiting join.
 * The private sole-client fence and locked Task/Workflow/Risky job bind
 * these snapshots. Only hashes leave the database, not row contents. */
#define PROOF_CAP (256U*1024U)
#define HASH(expr) "encode(sha256(convert_to((" expr ")::text,'UTF8')),'hex')"
#define PROOF_ARGS "WITH a AS MATERIALIZED (SELECT $1::uuid flow,$2::uuid task,$3::uuid risky,$4::uuid mapped_job),"
#define PROOF_QUERY(alias,expr,from,where) PROOF_ARGS \
    " selected AS MATERIALIZED (SELECT " alias ".id," HASH(expr) " AS sha," \
    " octet_length(to_jsonb(" alias ")::text) AS bytes FROM " from ",a WHERE " where " LIMIT 1025)" \
    " SELECT CASE WHEN count(*)<=1024 AND COALESCE(max(bytes),0)<=1048576 AND COALESCE(sum(bytes),0)<=8388608" \
    " THEN COALESCE(jsonb_agg(jsonb_build_object('id',id,'sha',sha) ORDER BY id),'[]'::jsonb)::text END FROM selected"
#define RENDER_SCOPE "e.workflow_id=a.flow"
#define RENDER_EXPECT "CASE WHEN a.risky IS NULL AND e.runtime_engine='rust-v2'" \
    " AND e.state IN ('queued','running','uploading','paused')" \
    " AND EXISTS(SELECT 1 FROM operation_inbox j,pipeline_runs w,tasks t" \
    " WHERE j.id=e.job_id AND j.runtime_engine='rust-v2' AND j.stage IN ('render','dubbing') AND j.status='awaiting'" \
    " AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id AND j.external_ticket=e.id::text" \
    " AND w.id=e.workflow_id AND w.engine='rust-v2' AND w.task_id=e.task_id AND t.id=e.task_id AND t.runtime_owner='rust')" \
    " THEN to_jsonb(e)||jsonb_build_object('state','canceled','lease_until',CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END," \
    " 'error_message','workflow canceled','finished_at',now(),'updated_at',now()) ELSE to_jsonb(e) END"
#define SUB_MATCH "EXISTS(SELECT 1 FROM vr2_jobs j WHERE j.workflow_id=a.flow AND j.stage='subtitle'" \
    " AND s.id=j.id AND s.operation_key=j.operation_key)"
#define SUB_SCOPE "(s.task_id=a.task OR " SUB_MATCH ")"
#define SUB_EXPECT "CASE WHEN a.risky IS NULL AND s.status::text IN ('queued','running') AND " SUB_MATCH \
    " THEN to_jsonb(s)||jsonb_build_object('status','failed','error_message','workflow canceled','lease_owner',NULL,'lease_until',NULL,'updated_at',now())" \
    " ELSE to_jsonb(s) END"
#define JOB_SCOPE "j.runtime_engine='rust-v2' AND j.workflow_id=a.flow"
#define JOB_EXPECT "CASE WHEN j.id=a.risky THEN to_jsonb(j)||jsonb_build_object('status','unknown','lease_token',NULL,'lease_until',NULL," \
    " 'last_error','canceled during external publish: verify platform result','updated_at',now())" \
    " WHEN a.risky IS NULL AND j.status IN ('pending','running','awaiting') THEN to_jsonb(j)||jsonb_build_object('status','canceled','lease_token',NULL,'lease_until',NULL,'updated_at',now())" \
    " ELSE to_jsonb(j) END"
#define DETAILS "'{\"recovery\":\"unknown\",\"error\":\"native publisher canceled while external result uncertain\",\"native_bilibili\":true,\"confirmed\":false,\"verify_platform_before_retry\":true}'::jsonb"
#define PUB_SCOPE "p.task_id=a.task"
#define PUB_EXPECT "CASE WHEN p.id=a.mapped_job THEN to_jsonb(p)||jsonb_build_object('state','unknown','upload_active',false," \
    " 'lease_owner',NULL,'lease_until',NULL,'heartbeat_at',now(),'finished_at',COALESCE(p.finished_at,now()),'updated_at',now()," \
    " 'response_json',CASE WHEN p.response_json IS NULL THEN " DETAILS \
    " WHEN jsonb_typeof(p.response_json)='object' THEN p.response_json||jsonb_build_object('previous_response',p.response_json)||" DETAILS \
    " ELSE jsonb_build_object('previous_response',p.response_json)||" DETAILS " END) ELSE to_jsonb(p) END"
#define PY_SCOPE "i.runtime_engine='python' AND (i.task_id=a.task OR i.operation_key='publish-job:'||a.mapped_job::text)"
#define PY_EXPECT "CASE WHEN i.operation_key='publish-job:'||a.mapped_job::text AND i.status='processing' AND i.lease_owner='rust-v2'" \
    " THEN to_jsonb(i)||jsonb_build_object('status','completed','result_json',CASE WHEN i.result_json IS NULL THEN " DETAILS \
    " ELSE jsonb_build_object('previous_result',i.result_json)||" DETAILS " END,'completed_at',now(),'lease_owner',NULL,'lease_until',NULL,'updated_at',now())" \
    " ELSE to_jsonb(i) END"
#define TASK_SCOPE "t.id=a.task"
#define TASK_EXPECT "CASE WHEN a.risky IS NULL AND t.status<>'published'::task_status THEN to_jsonb(t)||jsonb_build_object('status','canceled','stopped_status',NULL,'updated_at',now())" \
    " WHEN a.mapped_job IS NOT NULL AND t.runtime_owner='rust' AND t.status='publishing'::task_status THEN to_jsonb(t)||jsonb_build_object('status','failed'," \
    " 'error_code','PUBLISH_OUTCOME_UNKNOWN','error_message','Bilibili outcome uncertain: verify the archive on the platform before retry','updated_at',now())" \
    " ELSE to_jsonb(t) END"
#define FLOW_SCOPE "w.id=a.flow AND w.task_id=a.task AND w.engine='rust-v2'"
#define FLOW_EXPECT "CASE WHEN a.risky IS NULL THEN to_jsonb(w)||jsonb_build_object('state','canceled','updated_at',now())" \
    " ELSE to_jsonb(w)||jsonb_build_object('state','unknown','error_message','external publish outcome uncertain','updated_at',now()) END"
typedef struct {const char *expected,*actual;} proof_spec;
static const proof_spec proof_specs[]={
    {PROOF_QUERY("e",RENDER_EXPECT,"render_executions e",RENDER_SCOPE),PROOF_QUERY("e","to_jsonb(e)","render_executions e",RENDER_SCOPE)},
    {PROOF_QUERY("s",SUB_EXPECT,"subtitle_jobs s",SUB_SCOPE),PROOF_QUERY("s","to_jsonb(s)","subtitle_jobs s",SUB_SCOPE)},
    {PROOF_QUERY("j",JOB_EXPECT,"operation_inbox j",JOB_SCOPE),PROOF_QUERY("j","to_jsonb(j)","operation_inbox j",JOB_SCOPE)},
    {PROOF_QUERY("p",PUB_EXPECT,"publish_jobs p",PUB_SCOPE),PROOF_QUERY("p","to_jsonb(p)","publish_jobs p",PUB_SCOPE)},
    {PROOF_QUERY("i",PY_EXPECT,"operation_inbox i",PY_SCOPE),PROOF_QUERY("i","to_jsonb(i)","operation_inbox i",PY_SCOPE)},
    {PROOF_QUERY("t",TASK_EXPECT,"tasks t",TASK_SCOPE),PROOF_QUERY("t","to_jsonb(t)","tasks t",TASK_SCOPE)},
    {PROOF_QUERY("w",FLOW_EXPECT,"pipeline_runs w",FLOW_SCOPE),PROOF_QUERY("w","to_jsonb(w)","pipeline_runs w",FLOW_SCOPE)},
};
_Static_assert(sizeof(proof_specs)/sizeof(proof_specs[0])==PROOF_SET_COUNT,"cancel proof set count");
/* Preserve exact non-target rows. Multiple risky jobs, or an actually
 * submitting linked Bilibili batch with possible cross-flow auto-parent
 * settlement, require additional native preimage proof and are held before
 * mutation. Existing YouDub helper still supports its original batch path. */
static bool select_branch(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,vr_error *e){
    vr_db_result *r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id::text FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='publish'"
        " AND state IN ('running','awaiting') FOR UPDATE",1,(const char *const[]){o->workflow},&r,e))goto fail;
    if(shape(r,0,1)){vr_db_result_free(r);return true;}
    if(!shape(r,1,1)||!copy(r,0,o->predicted_risky,sizeof(o->predicted_risky))||!uuid(o->predicted_risky))goto fail;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT p.id::text,p.batch_id::text FROM publish_jobs p"
        " WHERE p.id=(SELECT COALESCE(configuration->'bilibili_direct_v1'->>'publish_job_id',configuration->>'bilibili_auto_job_id')::uuid"
        " FROM vr2_workflows WHERE id=$1::uuid) AND p.state='submitting' AND p.platform::text='bilibili' AND p.task_id=$2::uuid",
        2,(const char *const[]){o->workflow,o->task},&r,e))goto fail;
    if(shape(r,0,2)){vr_db_result_free(r);return true;}
    if(!shape(r,1,2)||vr_db_result_value(r,0,1,NULL)!=NULL||
       !copy(r,0,o->predicted_publish,sizeof(o->predicted_publish))||!uuid(o->predicted_publish))goto fail;
    vr_db_result_free(r);return true;
fail:
    vr_db_result_free(r);return false;
}
static bool capture_set(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,const char *sql,char **out,vr_error *e){
    vr_db_result *r=NULL;size_t n=0;bool ok=false;
    const char *p[]={o->workflow,o->task,o->predicted_risky[0]?o->predicted_risky:NULL,
        o->predicted_publish[0]?o->predicted_publish:NULL};
    if(!vr_db_transaction_query(tx,sql,4,p,&r,e)||!shape(r,1,1))goto done;
    const char *v=vr_db_result_value(r,0,0,&n);
    if(!v||!n||n>PROOF_CAP||memchr(v,0,n)||*out)goto done;
    *out=malloc(n+1U);if(!*out)goto done;
    memcpy(*out,v,n);(*out)[n]=0;ok=true;
done:
    vr_db_result_free(r);return ok;
}
static bool capture_expected(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,vr_error *e){
    if(!select_branch(tx,o,e))return false;
    for(size_t i=0;i<sizeof(proof_specs)/sizeof(proof_specs[0]);i++)
        if(!capture_set(tx,o,proof_specs[i].expected,&o->expected[i],e))return false;
    return true;
}
static void release_expected(vr_v2_workflow_cancel_owner *o){
    for(size_t i=0;i<sizeof(proof_specs)/sizeof(proof_specs[0]);i++){free(o->expected[i]);o->expected[i]=NULL;}
}
static bool proof(vr_db_transaction *tx,vr_v2_workflow_cancel_owner *o,vr_error *e){
    const char *kind=event_kind(&o->observation);
    if(!kind||!uuid(o->event_id)||o->observation.risky!=(o->predicted_risky[0]!=0)||
       (o->observation.risky&&strcmp(o->observation.risky_job,o->predicted_risky))||
       !truth(tx,"SELECT EXISTS(SELECT 1 FROM workflow_events WHERE id=$1::uuid"
       " AND workflow_id=$2::uuid AND kind=$3 AND job_id IS NOT DISTINCT FROM $4::uuid AND details='{}'::jsonb)",
       4,(const char *const[]){o->event_id,o->workflow,kind,o->observation.risky?o->observation.risky_job:NULL},e))return false;
    for(size_t i=0;i<sizeof(proof_specs)/sizeof(proof_specs[0]);i++){
        char *actual=NULL;
        bool ok=o->expected[i]&&capture_set(tx,o,proof_specs[i].actual,&actual,e)&&!strcmp(o->expected[i],actual);
        free(actual);if(!ok)return false;
    }
    return true;
}
/* WorkflowInfo is the original separate post-commit read. Fence the sole
 * private DB owner before and after the existing read core; every fence
 * is an acknowledged read-only commit and rechecks durable event/state. */
static bool read_fence(vr_db_pool *db,vr_v2_workflow_cancel_owner *o,const char *id,const atomic_bool *c,vr_error *e){
    vr_db_transaction *tx=NULL;
    bool ok=begin(db,&tx,o,id,c,true,e)&&proof(tx,o,e)&&identity(tx,o,db,id,c,e)&&commit(&tx,o,e);
    rollback(tx,o);return ok&&bound(o,db,id,c);
}
unsigned vr_v2_workflow_cancel_draft(vr_db_pool *db,vr_v2_workflow_cancel_owner *o,const char *id,
    const atomic_bool *c,vr_v2_workflow_cancel_outcome *out,char **response,size_t *length,vr_error *e){
    if(!e)return 500U;
    if(!out||*out!=VR_V2_CANCEL_HELD||!response||*response||!length||*length||
       !bound(o,db,id,c)||o->attempt_active||o->commit_ack||o->task[0]||o->original_state[0]||o->event_id[0]||
       o->observation.risky||o->observation.ordinary||o->observation.risky_job[0]||
       o->predicted_risky[0]||o->predicted_publish[0]){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow cancel owner not qualified");return 503U;
    }
    for(size_t i=0;i<PROOF_SET_COUNT;i++)if(o->expected[i]){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow cancel owner has retained proof");return 503U;
    }
    bool unused=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&unused,true)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow cancel owner already consumed");return 503U;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;unsigned status=503U;
    char *prepared=NULL;size_t bytes=0;
    *out=VR_V2_CANCEL_NO_WRITE;
    if(!begin(db,&tx,o,id,c,false,e)||
       !vr_db_transaction_query(tx,"SELECT task_id::text FROM vr2_workflows WHERE id=$1::uuid",
            1,(const char *const[]){id},&r,e))goto held;
    if(shape(r,0,1)){status=404U;vr_error_set(e,VR_ERROR_NOT_FOUND,"workflow not found");goto no_write;}
    if(!shape(r,1,1)||!copy(r,0,o->task,sizeof(o->task))||!uuid(o->task))goto held;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,
        (const char *const[]){o->task},&r,e)||!shape(r,1,1))goto held;
    char locked[37];if(!copy(r,0,locked,sizeof(locked))||strcmp(locked,o->task))goto held;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid"
        " AND external_ticket LIKE 'native-batch:%' AND state IN ('awaiting','unknown'))",
        1,(const char *const[]){id},&r,e)||!shape(r,1,1))goto held;
    const char *blocked=vr_db_result_value(r,0,0,NULL);
    if(!blocked)goto held;
    if(!strcmp(blocked,"t")){status=409U;vr_error_set(e,VR_ERROR_CONFLICT,"native batch publication already admitted; verify individual target receipts");goto no_write;}
    if(strcmp(blocked,"f"))goto held;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state,task_id::text FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){id},&r,e)||!shape(r,1,2)||!copy(r,0,o->original_state,sizeof(o->original_state))||
       !copy(r,1,locked,sizeof(locked))||strcmp(locked,o->task))goto held;
    if(strcmp(o->original_state,"running")&&strcmp(o->original_state,"paused")){
        status=409U;vr_error_set(e,VR_ERROR_CONFLICT,"cannot cancel %s workflow",o->original_state);goto no_write;
    }
    vr_db_result_free(r);r=NULL;
    if(!capture_expected(tx,o,e)||!identity(tx,o,db,id,c,e))goto held;
    /* Retain exact owned flow/task, branch and preimage digests prior to mutation.
     * Existing helper owns all original SQL and may have changed several
     * ledgers even if it returns an error. Never assume rollback succeeded. */
    o->attempt_active=true;*out=VR_V2_CANCEL_WRITE_ROLLBACK_UNCONFIRMED;
    if(vr_native_workflow_cancel_locked(tx,id,o->task,&o->observation,e)!=200||
       !event_capture(tx,o,e)||!proof(tx,o,e)||!identity(tx,o,db,id,c,e))goto held;
    *out=VR_V2_CANCEL_COMMIT_UNKNOWN;
    if(!commit(&tx,o,e))goto held;
    o->commit_ack=true;*out=VR_V2_CANCEL_COMMITTED_READBACK_HELD;
    if(!read_fence(db,o,id,c,e))goto held;
    status=vr_v2_workflow_read(db,id,true,&prepared,&bytes,e);
    vr_error fence_error={0};
    if(!read_fence(db,o,id,c,&fence_error))goto held;
    if(status==200U&&prepared&&bytes&&bytes<=RESPONSE_CAP){
        *response=prepared;*length=bytes;prepared=NULL;*out=VR_V2_CANCEL_COMMITTED;o->attempt_active=false;
        release_expected(o);vr_error_clear(e);goto done;
    }
    /* Acknowledged cancel remains recorded even if WorkflowInfo read fails. */
    if(status==404U){vr_error_set(e,VR_ERROR_NOT_FOUND,"workflow %s",id);goto done;}
    if(status==200U)goto held;
    goto done;
no_write:
    vr_db_result_free(r);r=NULL;
    {vr_error original=*e;
     if(!identity(tx,o,db,id,c,e)||!commit(&tx,o,e)||!bound(o,db,id,c))goto held;
     *e=original;}
    goto done;
held:
    if(o->attempt_active)o->tainted=true;
    status=503U;vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow cancel held; inspect retained outcome, do not retry");
done:
    vr_db_result_free(r);free(prepared);rollback(tx,o);return status;
}
