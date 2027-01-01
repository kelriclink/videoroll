#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_publish_lifecycle_draft.h"
#include "sau_process_bridge_internal.h"
#include "sau_native_runtime.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/publish_cancel_reconcile.h"
#include "videoroll/storage.h"
#include "videoroll/crypto.h"
#include "subtitle_request.h"
#include "sau_publish_lifecycle_sql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define ENGINE "rust-sau-publish"
#define JOIN " FROM outbox_events e JOIN publish_jobs j ON j.operation_key=e.operation_key AND j.id::text=e.aggregate_id" \
 " JOIN operation_inbox i ON i.operation_key=e.operation_key JOIN tasks t ON t.id=j.task_id "
#define PENDING " WHERE t.runtime_owner='rust' AND " VR_SAU_PENDING_FENCE VR_SAU_PENDING_READY
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool batch_enabled(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE) && VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE == 1
    return true;
#else
    return false;
#endif
}
static bool distinct(const char *self,const char *init){
#ifdef VR_SAU_NATIVE_RUNTIME
    (void)self;(void)init;return vr_sau_runtime_current();
#else
    char a[128],b[128];ssize_t n=readlink(self,a,sizeof(a)),m=readlink(init,b,sizeof(b));
    return n>0&&m>0&&n<(ssize_t)sizeof(a)&&m<(ssize_t)sizeof(b)&&(n!=m||memcmp(a,b,(size_t)n));
#endif
}
static bool isolated(const char *marker){
    char id[37];return marker&&vr_subtitle_uuid(marker,strlen(marker),id)&&!strcmp(marker,id)&&
       distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt");
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static int flag(vr_db_result *r,size_t c){
    const char *s=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,c,NULL):NULL;
    return s&&!strcmp(s,"t")?1:s&&!strcmp(s,"f")?0:-1;
}
static bool copy(vr_db_result *r,size_t c,char *dst,size_t cap,bool nullable){
    size_t n=0;const char *s=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,c,&n):NULL;
    if(!s){if(nullable){*dst=0;return true;}return false;}
    if(!n||n>=cap||memchr(s,0,n))return false;
    memcpy(dst,s,n);dst[n]=0;return true;
}
static bool pred(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,bool *yes,vr_error *e){
    if(!query(tx,sql,n,p,r,e))return false;
    int f=flag(*r,0);if(f<0)return false;*yes=f==1;return true;
}
static bool changed(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    unsigned long count=0;return query(tx,sql,n,p,r,e)&&vr_db_result_affected_rows(*r,&count)&&count==1UL;
}
static bool marker_tx(vr_db_transaction *tx,const char *m,vr_db_result **r,vr_error *e){
#ifdef VR_SAU_NATIVE_RUNTIME
        bool yes=false;return vr_sau_runtime_marker(m)&&pred(tx,"SELECT inet_server_addr() IS NULL",0,NULL,r,&yes,e)&&yes;
#else
    bool yes=false;return pred(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS("
      "SELECT 1 FROM app_settings WHERE key='b106.synthetic.sau-publish' AND value_json=to_jsonb($1::text))",1,&m,r,&yes,e)&&yes;
#endif
}
static bool begin(vr_db_pool *db,const char *m,const atomic_bool *cancel,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    if(!active(cancel)||!isolated(m))return hold(e,"SAU publication fixture not qualified");
    return vr_db_transaction_begin(db,tx,e)&&query(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&
      query(*tx,"SET LOCAL lock_timeout='2s'",0,NULL,r,e)&&marker_tx(*tx,m,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){
    bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;return ok;
}
int vr_sau_publish_admit_draft(vr_db_pool *db,bool enabled,const char *m,const char *p,const char *json,size_t n,
    const atomic_bool *cancel,char **response,vr_error *e){
    if(!response)return 500;
    *response=NULL;
    if(!enabled){hold(e,"conflict: SAU browser worker/outbox dispatch not explicitly enabled");return 409;}
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool ok=begin(db,m,cancel,&tx,&r,e);vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    /* Existing direct admission opens a new transaction; future fixture
     * wrapper must prove an exclusive owned DB and stable marker across
     * both, never rely on this preflight as production authorization. */
    if(!ok||!active(cancel))return 409;
    return vr_sau_direct_admission(db,p,json,n,response,e);
}
static bool id_ok(const char *raw,bool empty){
    char id[37];return (empty&&!*raw)||(vr_subtitle_uuid(raw,strlen(raw),id)&&!strcmp(raw,id));
}
static bool work_ok(const vr_sau_draft_work *w){
    char key[64];
    if(!w||!memchr(w->job,0,sizeof(w->job))||!memchr(w->event,0,sizeof(w->event))||
       !memchr(w->task,0,sizeof(w->task))||!memchr(w->account,0,sizeof(w->account))||!memchr(w->batch,0,sizeof(w->batch))||
       !memchr(w->key,0,sizeof(w->key))||!memchr(w->owner,0,sizeof(w->owner))||!memchr(w->platform,0,sizeof(w->platform))||
       !memchr(w->generation,0,sizeof(w->generation))||!id_ok(w->job,false)||!id_ok(w->event,false)||!id_ok(w->task,false)||!id_ok(w->account,true)||!id_ok(w->batch,true))return false;
    (void)snprintf(key,sizeof(key),"publish-job:%s",w->job);
    return !strcmp(key,w->key)&&!strncmp(w->owner,ENGINE ":",sizeof(ENGINE ":")-1U)&&id_ok(w->owner+sizeof(ENGINE ":")-1U,false)&&
       (!strcmp(w->platform,"douyin")||!strcmp(w->platform,"xiaohongshu")||!strcmp(w->platform,"kuaishou"));
}
static bool lock_parent(vr_db_transaction *tx,const vr_sau_draft_work *w,vr_db_result **r,vr_error *e){
    if(!query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->task},r,e)||vr_db_result_rows(*r)!=1U)return false;
    if(*w->account&&!query(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->account},r,e))return false;
    return true;
}
static bool lock_ledgers(vr_db_transaction *tx,const vr_sau_draft_work *w,vr_db_result **r,vr_error *e){
    return query(tx,"SELECT id FROM publish_jobs WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->job},r,e)&&vr_db_result_rows(*r)==1U&&
        query(tx,"SELECT id FROM outbox_events WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->event},r,e)&&vr_db_result_rows(*r)==1U&&
        query(tx,"SELECT id FROM operation_inbox WHERE operation_key=$1 FOR UPDATE",1,(const char *const[]){w->key},r,e)&&vr_db_result_rows(*r)==1U;
}
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
static bool claim_registry_authority(void){return vr_sau_runtime_current();}
#endif
static bool claim_impl(vr_db_pool *db,bool enabled,const char *m,unsigned timeout,const atomic_bool *cancel,
    vr_sau_draft_claim_result *result,vr_sau_draft_work *w,vr_sau_claim_capture_hook capture,void *context,vr_error *e){
    if(!result||!w)return false;
    *result=VR_SAU_DRAFT_HOLD;memset(w,0,sizeof(*w));
    if(!enabled||timeout<1U||timeout>14400U)return hold(e,"SAU native worker not qualified");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,yes=false;
    if(!begin(db,m,cancel,&tx,&r,e))goto done;
    if(!query(tx,"SELECT e.id::text,j.id::text,j.task_id::text,j.account_id::text" JOIN PENDING " ORDER BY e.available_at,e.created_at,e.id LIMIT 1",0,NULL,&r,e))goto done;
    if(!vr_db_result_rows(r)){*result=VR_SAU_DRAFT_EMPTY;ok=true;goto done;}
    if(!copy(r,0,w->event,37,false)||!copy(r,1,w->job,37,false)||!copy(r,2,w->task,37,false)||!copy(r,3,w->account,37,true)||
       !id_ok(w->event,false)||!id_ok(w->job,false)||!id_ok(w->task,false)||!id_ok(w->account,true))goto done;
    if(!query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,e)||
       !pred(tx,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)",0,NULL,&r,&yes,e))goto done;
    if(yes){*result=VR_SAU_DRAFT_EMPTY;ok=true;goto done;}
    if(!query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('videoroll:native-sau-publication',0))",0,NULL,&r,e)||
       !pred(tx,"SELECT EXISTS(SELECT 1 FROM outbox_events WHERE task_name='social_publisher.process_job' AND status='native_running')",0,NULL,&r,&yes,e))goto done;
    if(yes){*result=VR_SAU_DRAFT_EMPTY;ok=true;goto done;}
    if(!lock_parent(tx,w,&r,e)||!query(tx,"SELECT status::text,restart_generation::text FROM tasks WHERE id=$1::uuid",1,(const char *const[]){w->task},&r,e))goto done;
    char task_state[32];if(!copy(r,0,task_state,sizeof(task_state),false)||!copy(r,1,w->generation,sizeof(w->generation),false))goto done;
    if(!query(tx,"SELECT platform::text,state::text,operation_key,batch_id::text FROM publish_jobs WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->job},&r,e))goto done;
    char job_state[32];
    if(!copy(r,0,w->platform,sizeof(w->platform),false)||!copy(r,1,job_state,sizeof(job_state),false)||
       !copy(r,2,w->key,sizeof(w->key),false)||!copy(r,3,w->batch,37,true)||!lock_ledgers(tx,w,&r,e))goto done;
    const char *p[]={w->event,w->job,w->task,*w->account?w->account:NULL};
    if(!pred(tx,"SELECT EXISTS(SELECT 1" JOIN PENDING " AND e.id=$1::uuid AND j.id=$2::uuid AND j.task_id=$3::uuid AND j.account_id IS NOT DISTINCT FROM $4::uuid)",4,p,&r,&yes,e))goto done;
    if(!yes){*result=VR_SAU_DRAFT_EMPTY;ok=true;goto done;}
    if(strcmp(job_state,"submitting")){
        const char *s[]={w->key,job_state,w->job};
        if(!changed(tx,"UPDATE outbox_events SET status='native_completed',delivered_at=now(),updated_at=now() WHERE id=$1::uuid",1,p,&r,e)||
           !changed(tx,"UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object('status',$2::text,'job_id',$3::text),completed_at=now(),updated_at=now() WHERE operation_key=$1 AND runtime_engine='" ENGINE "' AND status='pending'",3,s,&r,e)||
           !active(cancel)||!marker_tx(tx,m,&r,e)||!commit(&tx,e))goto done;
        *result=VR_SAU_DRAFT_ACKNOWLEDGED;ok=true;goto done;
    }
    /* Batch claim remains hard-held in normal source build. In a
     * future separately qualified fixture build, lock exact owned batch and
     * require the expected target before any lease acquisition. */
    if(*w->batch){
        if(!batch_enabled()){ok=true;goto done;}
        if(!query(tx,"SELECT id::text FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",
           2,(const char *const[]){w->batch,w->task},&r,e)||vr_db_result_rows(r)!=1U)goto done;
        const char *target_params[]={w->batch,w->task,w->platform,*w->account?w->account:NULL};
        if(!pred(tx,"WITH b AS MATERIALIZED (SELECT CASE WHEN jsonb_typeof(expected_targets)='array'"
           " AND octet_length(expected_targets::text)<=65536 THEN expected_targets ELSE '[]'::jsonb END AS items"
           " FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid),"
           " targets AS (SELECT CASE WHEN jsonb_typeof(x.v->'platform')='string' THEN x.v->>'platform' END p,"
           " CASE WHEN jsonb_typeof(x.v->'account_id')='string' AND x.v->>'account_id'<>'' THEN x.v->>'account_id' ELSE 'default' END a,"
           " CASE WHEN jsonb_typeof(x.v->'key')='string' AND x.v->>'key'<>'' THEN x.v->>'key' END k"
           " FROM b CROSS JOIN LATERAL jsonb_array_elements(items) x(v))"
           " SELECT count(*) BETWEEN 1 AND 64 AND count(DISTINCT p||':'||a)=count(*)"
           " AND COALESCE(bool_and(p IN ('bilibili','douyin','xiaohongshu','kuaishou') AND (k IS NULL OR k=p||':'||a)),false)"
           " AND COALESCE(bool_or(p=$3::text AND a=COALESCE($4::text,'default')),false) FROM targets",4,target_params,&r,&yes,e)||!yes)goto done;
    }
    w->account_valid=false;
    if(*w->account){
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM accounts WHERE id=$1::uuid AND is_active AND check_state='valid' AND platform::text=$2)",2,(const char *const[]){w->account,w->platform},&r,&yes,e))goto done;
        w->account_valid=yes&&strcmp(task_state,"canceled")!=0;
    }
    if(!query(tx,"SELECT '" ENGINE ":'||gen_random_uuid()::text",0,NULL,&r,e)||!copy(r,0,w->owner,sizeof(w->owner),false)||!work_ok(w))goto done;
    char lease[16];(void)snprintf(lease,sizeof(lease),"%u",timeout+120U);
    const char *i[]={w->key,w->owner,lease},*j[]={w->job,w->owner,lease},*ev[]={w->event,w->owner,lease};
    if(!active(cancel)||!changed(tx,"UPDATE operation_inbox SET status='processing',lease_owner=$2,lease_until=now()+($3::bigint*interval '1 second'),heartbeat_at=now(),attempt_count=attempt_count+1,updated_at=now() WHERE operation_key=$1 AND runtime_engine='" ENGINE "' AND status='pending'",3,i,&r,e)||
       !changed(tx,"UPDATE publish_jobs SET lease_owner=$2,lease_until=now()+($3::bigint*interval '1 second'),heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid",3,j,&r,e)||
       !changed(tx,"UPDATE outbox_events SET status='native_running',lease_owner=$2,lease_until=now()+($3::bigint*interval '1 second'),heartbeat_at=now(),attempt_count=attempt_count+1,updated_at=now() WHERE id=$1::uuid",3,ev,&r,e)||
       !active(cancel)||!marker_tx(tx,m,&r,e)||
       (capture&&w->account_valid&&(!capture(context,tx,m,w,e)||!active(cancel)))||
       !commit(&tx,e))goto done;
    *result=VR_SAU_DRAFT_CLAIMED;ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!ok||*result!=VR_SAU_DRAFT_CLAIMED)memset(w,0,sizeof(*w));
    return ok;
}
bool vr_sau_publish_claim_draft(vr_db_pool *db,bool enabled,const char *m,unsigned timeout,const atomic_bool *cancel,
    vr_sau_draft_claim_result *result,vr_sau_draft_work *w,vr_error *e){
    return claim_impl(db,enabled,m,timeout,cancel,result,w,NULL,NULL,e);
}
bool vr_sau_publish_claim_with_capture_draft(vr_db_pool *db,bool enabled,const char *m,unsigned timeout,const atomic_bool *cancel,
    vr_sau_draft_claim_result *result,vr_sau_draft_work *w,vr_sau_claim_capture_hook capture,void *context,vr_error *e){
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
    if(claim_registry_authority()&&capture)return claim_impl(db,enabled,m,timeout,cancel,result,w,capture,context,e);
#else
    (void)db;(void)enabled;(void)m;(void)timeout;(void)cancel;(void)result;(void)w;(void)capture;(void)context;
#endif
    return hold(e,"SAU exact process claim registry authority unavailable");
}
#if defined(VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER == 1
/* The isolated observer gets only the proof captured inside this exact
 * claim transaction. No registry hook or executable is supplied by callers. */
static bool capture_observed(void *context,vr_db_transaction *tx,const char *marker,
    const vr_sau_draft_work *work,vr_error *error){
    return vr_sau_worker_claim_capture_draft(tx,marker,work,context,error);
}

bool vr_sau_publish_next_observed_draft(vr_db_pool *db,const char *marker,unsigned timeout,
    const atomic_bool *cancel,vr_sau_draft_claim_result *result,vr_sau_draft_work *work,
    vr_sau_worker_claim_proof **proof,vr_error *error){
    if(!result||!work||!proof||*proof||!timeout||timeout>14400U)return false;
    *result=VR_SAU_DRAFT_HOLD;
    memset(work,0,sizeof(*work));
    size_t count=0;
    if(!vr_sau_publish_recover_ack_draft(db,marker,cancel,&count,error)||
       !vr_sau_publish_recover_expired_draft(db,marker,cancel,&count,error))return false;
    if(!claim_impl(db,true,marker,timeout,cancel,result,work,capture_observed,proof,error)){
        vr_sau_worker_claim_proof_free(*proof);
        *proof=NULL;
        return false;
    }
    return true;
}
#endif
bool vr_sau_publish_media_snapshot_draft(vr_db_pool *db,const char *m,const vr_sau_draft_work *w,
    const atomic_bool *cancel,bool *owned,vr_error *e){
    if(!owned)return false;
    *owned=false;
    if(!work_ok(w)||(*w->batch&&!batch_enabled()))return hold(e,"SAU work identity not qualified");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,yes=false;
    if(!begin(db,m,cancel,&tx,&r,e)||!lock_parent(tx,w,&r,e)||!lock_ledgers(tx,w,&r,e))goto done;
    const char *p[]={w->job,w->task,w->owner};
    if(!query(tx,"SELECT CASE WHEN jsonb_typeof(meta_json->'video'->'key')='string' AND octet_length(meta_json->'video'->>'key')<=1024 THEN meta_json->'video'->>'key' END,"
      "CASE WHEN jsonb_typeof(meta_json->'cover'->'key')='string' AND octet_length(meta_json->'cover'->>'key')<=1024 THEN meta_json->'cover'->>'key' END,"
      "COALESCE(jsonb_typeof(meta_json->'meta'->'title')='string' AND btrim(meta_json->'meta'->>'title')<>'' AND jsonb_typeof(meta_json->'meta'->'desc')='string',false) "
      "FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND lease_owner=$3 AND state::text='submitting'",3,p,&r,e))goto done;
    char video[1025],cover[1025];
    if(!copy(r,0,video,sizeof(video),false)||!copy(r,1,cover,sizeof(cover),true)||flag(r,2)!=1){ok=true;goto done;}
    if(!vr_storage_key_valid(video,strlen(video))||(*cover&&!vr_storage_key_valid(cover,strlen(cover)))){ok=true;goto done;}
    if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text IN ('video_raw','video_final','video_dubbed'))",2,(const char *const[]){w->task,video},&r,&yes,e))goto done;
    if(!yes){ok=true;goto done;}
    if(*cover&&strcmp(w->platform,"douyin")){
        if(!pred(tx,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND storage_key=$2 AND kind::text='cover_image')",2,(const char *const[]){w->task,cover},&r,&yes,e))goto done;
        if(!yes){ok=true;goto done;}
    }
    *owned=true;ok=active(cancel);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(!ok)*owned=false;return ok;
}
bool vr_sau_publish_start_draft(const vr_sau_draft_work *w,vr_error *e){
    (void)w;
    /* Never write started_at, even for an admitted fixture lease. Exact
     * production media descriptors, credential snapshot, remaining lease,
     * process-group lifecycle and worker boundary are not qualified. */
    return hold(e,"SAU media/credential/browser start fence unqualified");
}

/* Only before-start failure and expired-owner uncertainty are representable.
 * Never synthesize submitted/published or a platform receipt. */
static bool finish_impl(vr_db_pool *db,const char *m,const vr_sau_draft_work *w,vr_sau_draft_outcome outcome,
    const atomic_bool *cancel,bool *recovered,vr_error *e){
    if(recovered)*recovered=false;
    if(!work_ok(w)||(*w->batch&&!batch_enabled()))return hold(e,"SAU finalization requires qualified nonbatch lease");
    bool expired=outcome==VR_SAU_DRAFT_EXPIRED;
    const char *message=NULL,*state=expired?"unknown":"failed",*parent=expired?"publishing":"failed";
    switch(outcome){
        case VR_SAU_DRAFT_BEFORE_ACCOUNT:message="task canceled or account not valid";break;
        case VR_SAU_DRAFT_BEFORE_MEDIA:message="SAU media or metadata validation failed";break;
        case VR_SAU_DRAFT_BEFORE_CREDENTIAL:message="SAU credentials unavailable or stale cookie file";break;
        case VR_SAU_DRAFT_BEFORE_FENCE:message="SAU task, credential or delivery fence changed before browser start";break;
        case VR_SAU_DRAFT_EXPIRED:message="SAU worker lease expired; verify platform before retry";break;
        default:return hold(e,"unsupported SAU outcome");
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,yes=false;
    if(!begin(db,m,cancel,&tx,&r,e)||!lock_parent(tx,w,&r,e)||!lock_ledgers(tx,w,&r,e))goto done;
    const char *params[]={w->event,w->job,w->task,*w->account?w->account:NULL,w->owner,w->key,w->platform,expired?"true":"false",*w->batch?w->batch:NULL};
    /* Exact owner and cross-ledger identity, no external evidence. A
     * before-start failure cannot overwrite even one started marker. */
    if(!pred(tx,"SELECT EXISTS(SELECT 1" JOIN " WHERE e.id=$1::uuid AND j.id=$2::uuid AND j.task_id=$3::uuid "
       " AND j.account_id IS NOT DISTINCT FROM $4::uuid AND j.batch_id IS NOT DISTINCT FROM $9::uuid AND j.platform::text=$7 "
       " AND j.operation_key=$6 AND j.lease_owner=$5 AND " VR_SAU_RUNNING_FENCE
       " AND (CASE WHEN $8::boolean THEN " VR_SAU_ALL_EXPIRED
       " ELSE j.lease_until IS NOT NULL AND e.lease_until IS NOT NULL AND i.lease_until IS NOT NULL "
       " AND j.started_at IS NULL AND i.started_at IS NULL AND j.finished_at IS NULL AND NOT j.upload_active AND j.upload_progress=0"
       " AND j.response_json IS NULL AND i.result_json IS NULL AND i.finished_at IS NULL"
       " AND e.attempt_count=1 AND i.attempt_count=1 AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb END))",
       9,params,&r,&yes,e))goto done;
    if(!yes){
        /* Another worker may have settled or renewed since the scan. Only
         * recovery can skip this candidate. Direct finishes still fail. */
        ok=recovered!=NULL&&active(cancel);
        goto done;
    }
    const char *pj[]={w->job,w->owner,state,message,w->task,*w->account?w->account:NULL,w->key,w->platform,expired?"true":"false",*w->batch?w->batch:NULL};
    if(!active(cancel)||!changed(tx,"WITH receipt AS MATERIALIZED (SELECT jsonb_build_object('driver','sau','runtime','rust','returncode',NULL::integer,'timed_out',false,"
      "'started',$9::boolean,'message',$4::text,'receipt_verified',false) AS value) UPDATE publish_jobs SET state=$3::publish_state,"
      "response_json=CASE WHEN response_json IS NULL THEN receipt.value WHEN jsonb_typeof(response_json)='object' THEN response_json||receipt.value||jsonb_build_object('previous_response',response_json)"
      " ELSE receipt.value||jsonb_build_object('previous_response',response_json) END,finished_at=COALESCE(finished_at,now()),lease_owner=NULL,lease_until=NULL,"
      " heartbeat_at=now(),updated_at=now() FROM receipt WHERE id=$1::uuid AND lease_owner=$2 AND state::text='submitting' AND task_id=$5::uuid "
      " AND account_id IS NOT DISTINCT FROM $6::uuid AND batch_id IS NOT DISTINCT FROM $10::uuid AND operation_key=$7 AND platform::text=$8 AND COALESCE(external_id,'')='' "
      " AND COALESCE(external_url,'')='' AND COALESCE(bvid,'')='' AND COALESCE(aid,'')=''",10,pj,&r,e))goto done;
    const char *in[]={w->key,w->owner,state,w->job};
    if(!changed(tx,"WITH receipt AS MATERIALIZED (SELECT jsonb_build_object('status',$3::text,'job_id',$4::text) AS value) "
       "UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json IS NULL THEN receipt.value "
       " ELSE receipt.value||jsonb_build_object('previous_result',result_json) END,completed_at=COALESCE(completed_at,now()),updated_at=now(),"
       "lease_owner=NULL,lease_until=NULL FROM receipt WHERE operation_key=$1 AND lease_owner=$2 AND runtime_engine='" ENGINE "' AND status='processing' "
       " AND lease_token IS NULL AND request_json->>'job_id'=$4",4,in,&r,e))goto done;
    const char *ev[]={w->event,w->owner,w->key,w->job};
    if(!changed(tx,"UPDATE outbox_events SET status='native_completed',delivered_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL "
       " WHERE id=$1::uuid AND lease_owner=$2 AND status='native_running' AND operation_key=$3 AND aggregate_type='publish_job' "
       " AND aggregate_id=$4 AND event_type='publish.dispatch' AND task_name='social_publisher.process_job' AND args_json->'args'=jsonb_build_array($4::text)",4,ev,&r,e))goto done;
    const char *pp[]={w->task,*w->generation?w->generation:NULL};
    if(!pred(tx,"SELECT runtime_owner='rust' AND stopped_status IS NULL AND status::text<>'canceled' AND ($2::int IS NULL OR restart_generation=$2::int) FROM tasks WHERE id=$1::uuid",2,pp,&r,&yes,e))goto done;
    if(yes&&*w->batch){
        if(!active(cancel)||!vr_publish_native_sau_batch_reconcile_draft(tx,w->task,w->batch,w->job,w->event,*w->generation?w->generation:NULL,m,e))goto done;
    }else if(yes){
        const char *tp[]={w->task,parent,expired?"SOCIAL_PUBLISH_UNKNOWN":"SOCIAL_PUBLISH_FAILED",message};
        if(!query(tx,"UPDATE tasks SET status=$2::task_status,error_code=$3,error_message=$4,updated_at=now() WHERE id=$1::uuid AND status::text NOT IN ('published','canceled')",4,tp,&r,e))goto done;
    }
    if(!active(cancel)||!marker_tx(tx,m,&r,e)||!commit(&tx,e))goto done;
    if(recovered)*recovered=true;
    ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
bool vr_sau_publish_finish_draft(vr_db_pool *db,const char *m,const vr_sau_draft_work *w,vr_sau_draft_outcome outcome,
    const atomic_bool *cancel,vr_error *e){
    return finish_impl(db,m,w,outcome,cancel,NULL,e);
}
bool vr_sau_publish_recover_ack_draft(vr_db_pool *db,const char *m,const atomic_bool *cancel,size_t *count,vr_error *e){
    if(!count)return false;
    *count=0;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;unsigned long n=0;
    if(!begin(db,m,cancel,&tx,&r,e)||
       !query(tx,"WITH settled AS (SELECT e.id" JOIN " WHERE t.runtime_owner='rust' AND " VR_SAU_TERMINAL_ACK_FENCE
         " ORDER BY e.lease_until,e.id LIMIT 32 FOR UPDATE OF t,j,e,i SKIP LOCKED) "
         "UPDATE outbox_events e SET status='native_completed',lease_owner=NULL,lease_until=NULL,delivered_at=now(),updated_at=now() FROM settled WHERE e.id=settled.id",0,NULL,&r,e)||
       !vr_db_result_affected_rows(r,&n)||n>32UL||!active(cancel)||!marker_tx(tx,m,&r,e)||!commit(&tx,e))goto done;
    *count=(size_t)n;ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
bool vr_sau_publish_recover_expired_draft(vr_db_pool *db,const char *m,const atomic_bool *cancel,size_t *count,vr_error *e){
    if(!count)return false;
    *count=0;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_sau_draft_work items[32]={0};bool ok=false;size_t n=0;
    if(!begin(db,m,cancel,&tx,&r,e)||
       !query(tx,"SELECT e.id::text,j.id::text,j.task_id::text,j.account_id::text,j.batch_id::text,j.platform::text,j.operation_key,j.lease_owner "
         JOIN " WHERE " VR_SAU_RUNNING_FENCE " AND " VR_SAU_ALL_EXPIRED
         /* Filter unsupported rows before LIMIT so they cannot hide a
          * recoverable delivery or abort the entire pass at work_ok(). */
         " AND j.lease_owner ~ '^" ENGINE ":[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$' "
         " AND ($1::boolean OR j.batch_id IS NULL) ORDER BY e.lease_until,e.id LIMIT 32",
         1,(const char *const[]){batch_enabled()?"true":"false"},&r,e))goto done;
    n=vr_db_result_rows(r);if(n>32U)goto done;
    for(size_t i=0;i<n;++i){
        vr_sau_draft_work *w=&items[i];char *outputs[]={w->event,w->job,w->task,w->account,w->batch,w->platform,w->key,w->owner};
        size_t caps[]={37,37,37,37,37,sizeof(w->platform),sizeof(w->key),sizeof(w->owner)};
        for(size_t c=0;c<8U;++c){
            size_t size=0;const char *v=vr_db_result_value(r,i,c,&size);
            if(!v&&(c==3U||c==4U))continue;
            if(!v||!size||size>=caps[c]||memchr(v,0,size))goto done;
            memcpy(outputs[c],v,size);outputs[c][size]=0;
        }
        if(!work_ok(w))goto done;
    }
    ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(!ok)return false;
    for(size_t i=0;i<n;++i){
        /* Historical recovery has no generation. Batch uses the same
         * qualified owned terminal transaction; never reacquire lease. */
        bool recovered;
        if(!active(cancel)||!finish_impl(db,m,&items[i],VR_SAU_DRAFT_EXPIRED,cancel,&recovered,e))return false;
        if(recovered)++*count;
    }
    return true;
}
