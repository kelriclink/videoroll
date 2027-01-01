#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_worker_observed_draft.h"
#include "sau_process_bridge_internal.h"
#include "sau_native_runtime.h"
#include "videoroll/publish_cancel_reconcile.h"
#include "videoroll/crypto.h"
#include "videoroll/agent_verification.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ENGINE "rust-sau-publish"
struct vr_sau_worker_claim_proof {
    vr_sau_draft_work work;
    char marker[37],metadata[65],name[65],credential[65],rotation[96],started_at[96];
    bool has_rotation,marked,attempted,finish_attempted;
};
struct vr_sau_refresh_commit_proof{
    vr_sau_draft_work work;char metadata[65],name[65],old_credential[65],rotation[96],started[96];bool consumed;
};
void vr_sau_worker_refresh_commit_free(vr_sau_refresh_commit_proof *p){
    if(p){vr_crypto_clear(p,sizeof(*p));free(p);}
}
static bool enabled(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER == 1
    return true;
#else
    return false;
#endif
}
static bool batch_enabled(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE) && VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE == 1
    return true;
#else
    return false;
#endif
}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static bool distinct(const char *a,const char *b){
#ifdef VR_SAU_NATIVE_RUNTIME
    (void)a;(void)b;return vr_sau_runtime_current();
#else
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
#endif
}
static bool uuid(const char *s){
    unsigned char b[16];if(!s||strlen(s)!=36U||!vr_agent_uuid_parse(s,36,b))return false;
    char out[37];int n=snprintf(out,sizeof(out),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
    return n==36&&!strcmp(out,s);
}
static bool isolated(const char *m){
    return uuid(m)&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt");
}
static bool work_ok(const vr_sau_draft_work *w){
    if(!w||!memchr(w->job,0,sizeof(w->job))||!memchr(w->event,0,sizeof(w->event))||
       !memchr(w->task,0,sizeof(w->task))||!memchr(w->account,0,sizeof(w->account))||!memchr(w->batch,0,sizeof(w->batch))||
       !memchr(w->key,0,sizeof(w->key))||!memchr(w->owner,0,sizeof(w->owner))||!memchr(w->platform,0,sizeof(w->platform))||
       !memchr(w->generation,0,sizeof(w->generation))||!uuid(w->job)||!uuid(w->event)||!uuid(w->task)||!uuid(w->account)||(*w->batch&&(!batch_enabled()||!uuid(w->batch)))||!*w->generation)return false;
    char key[64];(void)snprintf(key,sizeof(key),"publish-job:%s",w->job);
    return !strcmp(key,w->key)&&!strncmp(w->owner,ENGINE ":",sizeof(ENGINE ":")-1U)&&uuid(w->owner+sizeof(ENGINE ":")-1U)&&
       (!strcmp(w->platform,"douyin")||!strcmp(w->platform,"xiaohongshu")||!strcmp(w->platform,"kuaishou"));
}
static bool digest(const char *s){
    if(strlen(s)!=64U)return false;
    for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool row(vr_db_result *r){return vr_db_result_rows(r)==1U;}
static bool yes(vr_db_result *r){const char *v=row(r)?vr_db_result_value(r,0,0,NULL):NULL;return v&&!strcmp(v,"t");}
static bool copy(vr_db_result *r,size_t col,char *out,size_t cap,bool nullable){
    size_t n=0;const char *v=row(r)?vr_db_result_value(r,0,col,&n):NULL;
    if(!v){if(nullable){*out=0;return true;}return false;}
    if(!n||n>=cap||memchr(v,0,n))return false;
    memcpy(out,v,n);out[n]=0;return true;
}
static bool marker_tx(vr_db_transaction *tx,const char *m,vr_db_result **r,vr_error *e){
#ifdef VR_SAU_NATIVE_RUNTIME
    return vr_sau_runtime_marker(m)&&query(tx,"SELECT inet_server_addr() IS NULL",0,NULL,r,e)&&yes(*r);
#else
    return query(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS("
      "SELECT 1 FROM app_settings WHERE key='b106.synthetic.sau-publish' AND value_json=to_jsonb($1::text))",1,&m,r,e)&&yes(*r);
#endif
}
static bool begin(vr_db_pool *db,const char *m,const atomic_bool *cancel,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return enabled()&&db&&active(cancel)&&isolated(m)&&vr_db_transaction_begin(db,tx,e)&&
      query(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e)&&query(*tx,"SET LOCAL lock_timeout='2s'",0,NULL,r,e)&&marker_tx(*tx,m,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){bool ok=vr_db_transaction_commit(*tx,e);*tx=NULL;return ok;}
static bool changed(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e){
    unsigned long count=0;return query(tx,sql,n,p,r,e)&&vr_db_result_affected_rows(*r,&count)&&count==1U;
}
static vr_sau_worker_claim_view view(const vr_sau_worker_claim_proof *p){
    return (vr_sau_worker_claim_view){&p->work,p->metadata,p->name,p->credential,p->has_rotation?p->rotation:NULL};
}
void vr_sau_worker_claim_proof_free(vr_sau_worker_claim_proof *p){
    if(p){vr_crypto_clear(p,sizeof(*p));free(p);}
}
bool vr_sau_worker_claim_capture_draft(vr_db_transaction *tx,const char *m,const vr_sau_draft_work *w,
    vr_sau_worker_claim_proof **out,vr_error *e){
    if(!out)return false;
    *out=NULL;
    if(!enabled()||!tx||!isolated(m)||!work_ok(w))return hold(e,"SAU observed claim proof not qualified");
    vr_db_result *r=NULL;vr_sau_worker_claim_proof *p=NULL;bool ok=false;
    if(!marker_tx(tx,m,&r,e))goto done;
    const char *a[]={w->task,w->account,w->job,w->event,w->platform,w->key,w->owner,w->generation,*w->batch?w->batch:NULL};
    /* Exact physical writes of the same top-level B106 claim transaction,
     * no SAVEPOINT fixture. Store only canonical JSONB/stored-secret/name
     * SHA256 and finite typed rotation; no raw credential/meta/path leaves PG.
     * Caller already holds original Task -> Account -> Job -> Event -> Inbox. */
    static const char sql[]=
      "SELECT encode(sha256(convert_to(j.meta_json::text,'UTF8')),'hex'),"
      " encode(sha256(convert_to(a.name,'UTF8')),'hex'),encode(sha256(convert_to(a.secrets_encrypted,'UTF8')),'hex'),a.rotated_at::text"
      " FROM publish_jobs j JOIN tasks t ON t.id=j.task_id JOIN accounts a ON a.id=j.account_id"
      " JOIN operation_inbox i ON i.operation_key=j.operation_key JOIN outbox_events o ON o.operation_key=j.operation_key"
      " WHERE t.id=$1::uuid AND a.id=$2::uuid AND j.id=$3::uuid AND o.id=$4::uuid AND j.platform::text=$5::text"
      " AND j.operation_key=$6::text AND j.batch_id IS NOT DISTINCT FROM $9::uuid AND j.state::text='submitting' AND j.lease_owner=$7::text"
      " AND ($9::uuid IS NULL OR EXISTS(SELECT 1 FROM publish_batches b WHERE b.id=$9::uuid AND b.task_id=j.task_id))"
      " AND t.runtime_owner='rust' AND t.source_license::text<>'unknown' AND t.status::text<>'canceled' AND t.stopped_status IS NULL AND t.restart_generation=$8::integer"
       " AND a.is_active AND a.check_state='valid' AND a.platform::text=$5::text AND octet_length(a.secrets_encrypted) BETWEEN 1 AND 2097163"
      " AND (a.rotated_at IS NULL OR (isfinite(a.rotated_at) AND extract(year FROM a.rotated_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999))"
      " AND octet_length(j.meta_json::text)<=2097152 AND j.started_at IS NULL AND j.finished_at IS NULL"
      " AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')=''"
      " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp()"
      " AND o.status='native_running' AND o.lease_owner=$7::text AND o.delivered_at IS NULL AND o.aggregate_type='publish_job'"
      " AND o.aggregate_id=j.id::text AND o.event_type='publish.dispatch' AND o.task_name='social_publisher.process_job' AND o.args_json->'args'=jsonb_build_array(j.id::text)"
      " AND isfinite(o.lease_until) AND o.lease_until>clock_timestamp()"
      " AND i.runtime_engine='" ENGINE "' AND i.status='processing' AND i.lease_owner=$7::text AND i.lease_token IS NULL AND i.completed_at IS NULL"
      " AND i.request_json->>'job_id'=j.id::text AND isfinite(i.lease_until) AND i.lease_until>clock_timestamp()"
      " AND j.xmin::text=(txid_current()%4294967296)::text AND i.xmin::text=(txid_current()%4294967296)::text AND o.xmin::text=(txid_current()%4294967296)::text"
      " AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=o.operation_key AND dup.id<>o.id)";
    if(!query(tx,sql,9,a,&r,e)||!row(r))goto done;
    p=calloc(1,sizeof(*p));if(!p)goto done;
    if(!copy(r,0,p->metadata,sizeof(p->metadata),false)||!copy(r,1,p->name,sizeof(p->name),false)||
       !copy(r,2,p->credential,sizeof(p->credential),false)||!copy(r,3,p->rotation,sizeof(p->rotation),true)||
       !digest(p->metadata)||!digest(p->name)||!digest(p->credential))goto done;
    memcpy(p->marker,m,37);p->work=*w;p->has_rotation=*p->rotation!=0;*out=p;p=NULL;ok=true;
done:
    vr_db_result_free(r);vr_sau_worker_claim_proof_free(p);
    return ok?true:hold(e,"SAU observed claim proof not qualified");
}
/* Only a successful earlier marker preflight may invoke independently
 * qualified local descriptor/credential or terminal observer callback.
 * No lock held across the callback; no callback implementation here. */
/* Read a committed snapshot before preflight and again just before simulated
 * dispatch. The latter must see the exact started marker and enough lease
 * for the bounded execution. Do not hold DB locks across either callback. */
static bool claim_visible(vr_db_pool *db,const char *m,const vr_sau_worker_claim_proof *p,
    const char *started,unsigned min_remaining,const atomic_bool *cancel,bool *rejected,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    const vr_sau_draft_work *w=&p->work;
    if(!begin(db,m,cancel,&tx,&r,e))goto done;
    char remaining[16];(void)snprintf(remaining,sizeof(remaining),"%u",min_remaining);
    const char *a[]={w->task,w->account,w->job,w->event,w->platform,w->key,w->owner,w->generation,
        p->metadata,p->name,p->credential,p->has_rotation?p->rotation:NULL,*w->batch?w->batch:NULL,started,remaining};
    if(!query(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs j JOIN tasks t ON t.id=j.task_id"
       " JOIN accounts a ON a.id=j.account_id JOIN operation_inbox i ON i.operation_key=j.operation_key"
       " JOIN outbox_events o ON o.operation_key=j.operation_key AND o.id=$4::uuid"
       " WHERE t.id=$1::uuid AND a.id=$2::uuid AND j.id=$3::uuid AND j.platform::text=$5::text AND j.operation_key=$6::text"
       " AND j.batch_id IS NOT DISTINCT FROM $13::uuid AND j.state::text='submitting' AND j.lease_owner=$7::text"
       " AND j.started_at IS NOT DISTINCT FROM $14::timestamptz AND j.finished_at IS NULL"
       " AND ($13::uuid IS NULL OR EXISTS(SELECT 1 FROM publish_batches b WHERE b.id=$13::uuid AND b.task_id=j.task_id))"
       " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp()+($15::bigint*interval '1 second')"
       " AND t.runtime_owner='rust' AND t.source_license::text<>'unknown'"
       " AND t.status::text<>'canceled' AND t.stopped_status IS NULL AND t.restart_generation=$8::integer"
       " AND a.is_active AND a.check_state='valid' AND a.platform::text=$5::text"
       " AND encode(sha256(convert_to(j.meta_json::text,'UTF8')),'hex')=$9::text"
       " AND encode(sha256(convert_to(a.name,'UTF8')),'hex')=$10::text"
       " AND encode(sha256(convert_to(a.secrets_encrypted,'UTF8')),'hex')=$11::text AND a.rotated_at IS NOT DISTINCT FROM $12::timestamptz"
       " AND ($14::timestamptz IS NULL OR NOT EXISTS(SELECT 1 FROM operation_inbox login"
       " WHERE login.runtime_engine='rust-sau-login' AND login.status IN ('pending','processing')"
       " AND login.request_json->>'platform'=a.platform::text AND login.request_json->>'account_name'=a.name))"
       " AND NOT j.upload_active AND j.upload_progress=0 AND j.response_json IS NULL"
       " AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')=''"
       " AND i.runtime_engine='" ENGINE "' AND i.status='processing' AND i.lease_owner=$7::text AND i.lease_token IS NULL AND i.completed_at IS NULL"
       " AND i.started_at IS NULL AND i.finished_at IS NULL AND i.result_json IS NULL AND i.attempt_count=1"
       " AND i.request_json->>'job_id'=j.id::text AND isfinite(i.lease_until) AND i.lease_until>clock_timestamp()+($15::bigint*interval '1 second')"
       " AND o.status='native_running' AND o.lease_owner=$7::text AND o.delivered_at IS NULL AND o.aggregate_type='publish_job'"
       " AND o.aggregate_id=j.id::text AND o.event_type='publish.dispatch' AND o.task_name='social_publisher.process_job'"
       " AND o.args_json->'args'=jsonb_build_array(j.id::text) AND COALESCE(o.args_json->'kwargs','{}'::jsonb)='{}'::jsonb AND o.attempt_count=1"
       " AND isfinite(o.lease_until) AND o.lease_until>clock_timestamp()+($15::bigint*interval '1 second')"
       " AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=o.operation_key AND dup.id<>o.id))",15,a,&r,e))goto done;
    if(!yes(r)){
        const char *visible=row(r)?vr_db_result_value(r,0,0,NULL):NULL;
        *rejected=visible&&!strcmp(visible,"f");
        goto done;
    }
    ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* Only a successful SELECT with no match proves a fence rejection. A
 * statement error, failed verifier or ambiguous commit must stay HELD. */
static bool matched(vr_db_result *r,bool *rejected){
    *rejected=vr_db_result_rows(r)==0;
    return row(r);
}
static bool mark_started(vr_db_pool *db,const char *m,
    vr_sau_worker_claim_proof *p,unsigned timeout,vr_sau_worker_preflight preflight,void *context,
    const atomic_bool *cancel,bool *rejected,vr_error *e){
    *rejected=false;
    if(!enabled()||!p||!m||strcmp(m,p->marker)||p->marked||p->attempted||!preflight||
       !timeout||timeout>14400U||!claim_visible(db,m,p,NULL,0,cancel,rejected,e))return hold(e,"SAU start proof not qualified");
    vr_sau_worker_claim_view snapshot=view(p);
    if(!preflight(context,&snapshot,cancel,e)||!active(cancel))return hold(e,"SAU media/credential descriptor proof not qualified");
    p->attempted=true; /* never blindly retry uncertain start commit */
    const vr_sau_draft_work *w=&p->work;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!begin(db,m,cancel,&tx,&r,e))goto done;
    if(!query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' AND source_license::text<>'unknown'"
       " AND status::text<>'canceled' AND stopped_status IS NULL AND restart_generation=$2::integer FOR UPDATE",
       2,(const char *const[]){w->task,w->generation},&r,e)||!matched(r,rejected))goto done;
    /* Equivalent current name/secret/rotation comparison to Rust Work
     * snapshot, using DB-only digests. No raw credential returns. */
    const char *a[]={w->account,w->platform,p->name,p->credential,p->has_rotation?p->rotation:NULL};
    if(!query(tx,"SELECT id FROM accounts WHERE id=$1::uuid AND is_active AND check_state='valid' AND platform::text=$2::text"
       " AND encode(sha256(convert_to(name,'UTF8')),'hex')=$3::text"
       " AND encode(sha256(convert_to(secrets_encrypted,'UTF8')),'hex')=$4::text AND rotated_at IS NOT DISTINCT FROM $5::timestamptz FOR UPDATE",5,a,&r,e)||!matched(r,rejected))goto done;
    if(!query(tx,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM accounts a JOIN operation_inbox i ON i.runtime_engine='rust-sau-login'"
       " AND i.status IN ('pending','processing') AND i.request_json->>'platform'=a.platform::text AND i.request_json->>'account_name'=a.name"
       " WHERE a.id=$1::uuid)",1,(const char *const[]){w->account},&r,e)||!matched(r,rejected))goto done;
    char remaining[16];(void)snprintf(remaining,sizeof(remaining),"%u",timeout+30U);
    const char *j[]={w->job,w->task,w->account,w->platform,w->key,p->metadata,w->owner,remaining,*w->batch?w->batch:NULL};
    if(!query(tx,"SELECT id FROM publish_jobs WHERE id=$1::uuid AND task_id=$2::uuid AND account_id IS NOT DISTINCT FROM $3::uuid AND batch_id IS NOT DISTINCT FROM $9::uuid"
       " AND platform::text=$4::text AND operation_key=$5::text AND encode(sha256(convert_to(meta_json::text,'UTF8')),'hex')=$6::text"
       " AND lease_owner=$7::text AND isfinite(lease_until) AND lease_until>clock_timestamp()+($8::bigint*interval '1 second')"
       " AND state::text='submitting' AND started_at IS NULL AND finished_at IS NULL AND COALESCE(external_id,'')=''"
       " AND NOT upload_active AND upload_progress=0 AND response_json IS NULL"
       " AND COALESCE(external_url,'')='' AND COALESCE(bvid,'')='' AND COALESCE(aid,'')='' FOR UPDATE",9,j,&r,e)||!matched(r,rejected))goto done;
    const char *o[]={w->event,w->key,w->job,w->owner,remaining};
    if(!query(tx,"SELECT id FROM outbox_events WHERE id=$1::uuid AND operation_key=$2::text AND aggregate_type='publish_job' AND aggregate_id=$3::text"
       " AND event_type='publish.dispatch' AND task_name='social_publisher.process_job' AND args_json->'args'=jsonb_build_array($3::text)"
       " AND COALESCE(args_json->'kwargs','{}'::jsonb)='{}'::jsonb AND attempt_count=1"
       " AND status='native_running' AND lease_owner=$4::text AND delivered_at IS NULL AND isfinite(lease_until)"
       " AND lease_until>clock_timestamp()+($5::bigint*interval '1 second') FOR UPDATE",5,o,&r,e)||!matched(r,rejected))goto done;
    const char *i[]={w->key,w->job,w->owner,remaining};
    if(!query(tx,"SELECT id FROM operation_inbox WHERE operation_key=$1::text AND runtime_engine='" ENGINE "' AND status='processing' AND request_json->>'job_id'=$2::text"
       " AND started_at IS NULL AND finished_at IS NULL AND result_json IS NULL AND attempt_count=1"
       " AND lease_owner=$3::text AND lease_token IS NULL AND completed_at IS NULL AND isfinite(lease_until)"
       " AND lease_until>clock_timestamp()+($4::bigint*interval '1 second') FOR UPDATE",4,i,&r,e)||!matched(r,rejected))goto done;
    if(*w->batch&&(!query(tx,"SELECT id FROM publish_batches WHERE id=$1::uuid AND task_id=$2::uuid",
        2,(const char *const[]){w->batch,w->task},&r,e)||!row(r)))goto done;
    if(!active(cancel)||!marker_tx(tx,m,&r,e)||
       !query(tx,"UPDATE publish_jobs SET started_at=now(),updated_at=now() WHERE id=$1::uuid AND started_at IS NULL RETURNING started_at::text",
          1,(const char *const[]){w->job},&r,e)||!copy(r,0,p->started_at,sizeof(p->started_at),false)||!commit(&tx,e))goto done;
    p->marked=true;ok=true;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return ok?true:hold(e,"SAU durable start marker could not be confirmed");
}

bool vr_sau_worker_mark_started_draft(vr_db_pool *db,const char *m,
    vr_sau_worker_claim_proof *p,unsigned timeout,vr_sau_worker_preflight preflight,void *context,
    const atomic_bool *cancel,vr_error *e){
    bool rejected;
    return mark_started(db,m,p,timeout,preflight,context,cancel,&rejected,e);
}

#if defined(VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER == 1
vr_sau_step_result vr_sau_publish_step_draft(vr_db_pool *db, const char *marker, unsigned timeout,
    const vr_sau_step_ops *ops, const atomic_bool *cancel, vr_error *error){
    vr_sau_step_result result = VR_SAU_STEP_HELD;
    vr_sau_draft_claim_result claim;
    vr_sau_draft_work work;
    vr_sau_worker_claim_proof *proof = NULL;
    vr_sau_draft_outcome reason = VR_SAU_DRAFT_BEFORE_ACCOUNT;
    bool owned = false, rejected = false;
    vr_error internal = {0};
    if (!ops || !ops->preflight || !ops->simulate || !ops->observe || !active(cancel) ||
        !vr_sau_publish_next_observed_draft(db, marker, timeout, cancel, &claim, &work, &proof, &internal))
        goto done;
    if (claim == VR_SAU_DRAFT_EMPTY) { result = VR_SAU_STEP_IDLE; goto done; }
    if (claim == VR_SAU_DRAFT_ACKNOWLEDGED) { result = VR_SAU_STEP_ACK; goto done; }
    if (claim != VR_SAU_DRAFT_CLAIMED || *work.batch) goto done;
    if (!work.account_valid) goto reject;
    if (!vr_sau_publish_media_snapshot_draft(db, marker, &work, cancel, &owned, &internal)) goto done;
    if (!owned) { reason = VR_SAU_DRAFT_BEFORE_MEDIA; goto reject; }
    if (!mark_started(db, marker, proof, timeout, ops->preflight, ops->context, cancel, &rejected, &internal)) {
        /* RETURNING succeeded but COMMIT may have lost its acknowledgement. */
        if (proof && proof->started_at[0]) { result = VR_SAU_STEP_VERIFY; goto done; }
        if (!rejected) goto done;
        reason = VR_SAU_DRAFT_BEFORE_FENCE;
        goto reject;
    }
    /* Never fall through to before-start settlement once the marker is durable. */
    result = VR_SAU_STEP_VERIFY;
    if (claim_visible(db, marker, proof, proof->started_at, timeout, cancel, &rejected, &internal) &&
        active(cancel) && ops->simulate(ops->context, &proof->work, proof->started_at, &internal) && active(cancel) &&
        vr_sau_worker_finish_observed_draft(db, marker, proof, ops->observe, ops->context, cancel, &internal))
        result = VR_SAU_STEP_SETTLED;
    goto done;
reject:
    if (active(cancel) && vr_sau_publish_finish_draft(db, marker, &work, reason, cancel, &internal))
        result = VR_SAU_STEP_REJECTED;
done:
    vr_sau_worker_claim_proof_free(proof);
    if (result == VR_SAU_STEP_HELD) hold(error, "SAU isolated publish step held");
    if (result == VR_SAU_STEP_VERIFY) hold(error, "SAU start or result uncertain; verify before retry");
    return result;
}
#endif

typedef struct {
    const char *state,*message,*code;
    bool timed_out;
    char code_text[16];
} outcome;
static bool classify(const vr_sau_observed_exit *v,outcome *out,bool allow_refresh,vr_error *e){
    *out=(outcome){.state="unknown"};
    if(!v->cleanup_confirmed||(v->refreshed_credential_available&&(!allow_refresh||v->kind!=VR_SAU_OBS_EXIT||v->exit_code!=0)))
        return hold(e,"SAU process ownership/cleanup or refreshed credential outcome not qualified");
    switch(v->kind){
    case VR_SAU_OBS_EXIT:
        if(v->exit_code<0||v->exit_code>255||v->signal)return hold(e,"SAU exit result not qualified");
        (void)snprintf(out->code_text,sizeof(out->code_text),"%d",(int)v->exit_code);
        out->code=out->code_text;
        if(!v->exit_code){
            out->state="submitted";
            out->message="SAU CLI completed; platform receipt not independently verified";
        }else out->message="SAU browser returned failure after start; verify platform before retry";
        break;
    case VR_SAU_OBS_SIGNAL:
        if(v->signal<1||v->signal>64||v->exit_code)return hold(e,"SAU signal result not qualified");
        out->message="SAU browser returned failure after start; verify platform before retry";break;
    case VR_SAU_OBS_TIMEOUT:
        if(v->signal||v->exit_code)return hold(e,"SAU timeout result not qualified");
        out->timed_out=true;out->message="SAU upload timed out; verify platform before retry";break;
    case VR_SAU_OBS_SPAWN_FAILURE:
        if(v->signal||v->exit_code)return hold(e,"SAU spawn result not qualified");
        out->message="SAU browser could not be started after durable start marker";break;
    case VR_SAU_OBS_INTERRUPTED:
        if(v->signal||v->exit_code)return hold(e,"SAU interruption not qualified");
        out->message="SAU browser execution interrupted";break;
    default:return hold(e,"SAU execution result not recognized");
    }
    return true;
}
static bool observed_fence(vr_db_transaction *tx,const vr_sau_worker_claim_proof *p,vr_db_result **r,vr_error *e){
    const vr_sau_draft_work *w=&p->work;
    const char *a[]={w->job,w->task,w->account,w->event,w->platform,w->key,w->owner,p->started_at,*w->batch?w->batch:NULL};
    /* This exact started execution may settle even after elapsed lease
     * deadline if no other owner has replaced it. Rust finalize uses owner,
     * not fresh deadline; competing expiry/recovery serializes on Task. */
    static const char sql[]=
      "SELECT EXISTS(SELECT 1 FROM publish_jobs j JOIN operation_inbox i ON i.operation_key=j.operation_key"
      " JOIN outbox_events o ON o.operation_key=j.operation_key AND o.id=$4::uuid"
      " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.account_id IS NOT DISTINCT FROM $3::uuid AND j.batch_id IS NOT DISTINCT FROM $9::uuid"
      " AND j.platform::text=$5::text AND j.operation_key=$6::text AND j.state::text='submitting' AND j.lease_owner=$7::text"
      " AND j.started_at=$8::timestamptz AND j.finished_at IS NULL AND j.lease_until IS NOT NULL"
      " AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')=''"
      " AND o.status='native_running' AND o.lease_owner=$7::text AND o.lease_until IS NOT NULL AND o.delivered_at IS NULL"
      " AND o.aggregate_type='publish_job' AND o.aggregate_id=j.id::text AND o.event_type='publish.dispatch'"
      " AND o.task_name='social_publisher.process_job' AND o.args_json->'args'=jsonb_build_array(j.id::text)"
      " AND i.runtime_engine='" ENGINE "' AND i.status='processing' AND i.lease_owner=$7::text AND i.lease_until IS NOT NULL AND i.lease_token IS NULL"
      " AND i.completed_at IS NULL AND i.request_json->>'job_id'=j.id::text"
      " AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=o.operation_key AND dup.id<>o.id))";
    return query(tx,sql,9,a,r,e)&&yes(*r);
}
static bool observed_visible(vr_db_pool *db,const char *m,const vr_sau_worker_claim_proof *p,
    const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    bool ok=begin(db,m,cancel,&tx,&r,e)&&observed_fence(tx,p,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool refresh_registry_authority(void){return vr_sau_runtime_current();}
static bool finish_impl(vr_db_pool *db,const char *m,
    vr_sau_worker_claim_proof *p,vr_sau_worker_observer observer,void *context,
    vr_sau_refresh_write_hook refresh,void *refresh_context,vr_sau_refresh_commit_proof **committed,const atomic_bool *cancel,vr_error *e){
    if(!enabled()||!p||!m||strcmp(m,p->marker)||!p->marked||p->finish_attempted||!observer||
       !work_ok(&p->work)||!observed_visible(db,m,p,cancel,e))return hold(e,"SAU observed finalization not qualified");
    /* No arbitrary caller-provided exit status. Observer is a separately
     * qualified owner of that exact process and durable marker. It may
     * only report a terminal outcome, never execute a browser or retry. */
    vr_sau_worker_claim_view snapshot=view(p);vr_sau_observed_exit observed={0};outcome result={0};
    p->finish_attempted=true;
    if(!observer(context,&snapshot,p->started_at,&observed,cancel,e)||!active(cancel)||!classify(&observed,&result,refresh!=NULL,e))
        return hold(e,"SAU observed process result not qualified");
    const vr_sau_draft_work *w=&p->work;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    vr_sau_refresh_commit_proof *ticket=NULL;
    const char *phase="allocate refresh commit proof";
    if(observed.refreshed_credential_available){
        if(!committed||*committed||(ticket=calloc(1,sizeof(*ticket)))==NULL)goto done;
        ticket->work=*w;memcpy(ticket->metadata,p->metadata,65U);memcpy(ticket->name,p->name,65U);
        memcpy(ticket->old_credential,p->credential,65U);memcpy(ticket->rotation,p->rotation,sizeof(ticket->rotation));
        memcpy(ticket->started,p->started_at,sizeof(ticket->started));
    }
    phase="begin receipt transaction";
    if(!begin(db,m,cancel,&tx,&r,e))goto done;
    /* Original Task->Account->job->event->inbox order. Parent may now
     * have changed; old receipt still settles, but task update is fenced. */
    phase="lock ledgers and recheck execution fence";
    if(!query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->task},&r,e)||!row(r)||
       !query(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->account},&r,e)||
       !query(tx,"SELECT id FROM publish_jobs WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->job},&r,e)||!row(r)||
       !query(tx,"SELECT id FROM outbox_events WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){w->event},&r,e)||!row(r)||
       !query(tx,"SELECT id FROM operation_inbox WHERE operation_key=$1::text FOR UPDATE",1,(const char *const[]){w->key},&r,e)||!row(r)||
       !observed_fence(tx,p,&r,e))goto done;
    const char *j[]={w->job,w->owner,result.state,result.code,result.timed_out?"true":"false",result.message,
      w->task,w->account,w->key,w->platform,p->started_at,*w->batch?w->batch:NULL};
    phase="write publication receipt";
    if(!active(cancel)||!changed(tx,"WITH receipt AS MATERIALIZED (SELECT jsonb_build_object('driver','sau','runtime','rust','returncode',$4::integer,"
       "'timed_out',$5::boolean,'started',true,'message',$6::text,'receipt_verified',false) value)"
       " UPDATE publish_jobs SET state=$3::publish_state,response_json=CASE WHEN response_json IS NULL THEN receipt.value"
       " WHEN jsonb_typeof(response_json)='object' THEN response_json||receipt.value||jsonb_build_object('previous_response',response_json)"
       " ELSE receipt.value||jsonb_build_object('previous_response',response_json) END,finished_at=COALESCE(finished_at,now()),"
       " lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),updated_at=now() FROM receipt"
       " WHERE id=$1::uuid AND lease_owner=$2::text AND state::text='submitting' AND task_id=$7::uuid"
       " AND account_id IS NOT DISTINCT FROM $8::uuid AND batch_id IS NOT DISTINCT FROM $12::uuid AND operation_key=$9::text AND platform::text=$10::text"
       " AND started_at=$11::timestamptz AND COALESCE(external_id,'')='' AND COALESCE(external_url,'')='' AND COALESCE(bvid,'')='' AND COALESCE(aid,'')=''",12,j,&r,e))goto done;
    /* Original finalize conditional credential update after publication
     * receipt and before inbox/outbox/batch, same transaction. Hook
     * owns process cookie, original credential CAS, no raw DTO. */
    phase="conditional credential refresh";
    if(observed.refreshed_credential_available&&(!refresh_registry_authority()||!refresh||
       !refresh(refresh_context,tx,&snapshot,p->started_at,e)))goto done;
    const char *i[]={w->key,w->owner,result.state,w->job};
    phase="settle inbox";
    if(!changed(tx,"WITH receipt AS MATERIALIZED (SELECT jsonb_build_object('status',$3::text,'job_id',$4::text) value)"
       " UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json IS NULL THEN receipt.value"
       " ELSE receipt.value||jsonb_build_object('previous_result',result_json) END,completed_at=COALESCE(completed_at,now()),"
       " updated_at=now(),lease_owner=NULL,lease_until=NULL FROM receipt WHERE operation_key=$1::text AND lease_owner=$2::text"
       " AND runtime_engine='" ENGINE "' AND status='processing' AND lease_token IS NULL AND request_json->>'job_id'=$4::text",4,i,&r,e))goto done;
    const char *o[]={w->event,w->owner,w->key,w->job};
    phase="settle outbox";
    if(!changed(tx,"UPDATE outbox_events SET status='native_completed',delivered_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL"
       " WHERE id=$1::uuid AND lease_owner=$2::text AND status='native_running' AND operation_key=$3::text AND aggregate_type='publish_job'"
       " AND aggregate_id=$4::text AND event_type='publish.dispatch' AND task_name='social_publisher.process_job' AND args_json->'args'=jsonb_build_array($4::text)",4,o,&r,e))goto done;
    phase="reconcile parent task or batch";
    const char *parent[]={w->task,w->generation};
    if(!query(tx,"SELECT runtime_owner='rust' AND stopped_status IS NULL AND status::text<>'canceled' AND restart_generation=$2::integer FROM tasks WHERE id=$1::uuid",2,parent,&r,e)||!row(r))goto done;
    const char *valid=vr_db_result_value(r,0,0,NULL);
    if(!valid||(strcmp(valid,"t")&&strcmp(valid,"f")))goto done;
    if(!strcmp(valid,"t")&&*w->batch){
        if(!active(cancel)||!vr_publish_native_sau_observed_batch_reconcile_draft(tx,w->task,w->batch,w->job,w->event,
            w->generation,p->started_at,m,e))goto done;
    }else if(!strcmp(valid,"t")){
        const char *task[]={w->task,!strcmp(result.state,"submitted")?"SOCIAL_PUBLISH_UNVERIFIED":"SOCIAL_PUBLISH_UNKNOWN",result.message};
        if(!query(tx,"UPDATE tasks SET status='publishing'::task_status,error_code=$2::text,error_message=$3::text,updated_at=now()"
           " WHERE id=$1::uuid AND status::text NOT IN ('published','canceled')",3,task,&r,e))goto done;
    }
    phase="commit receipt transaction";
    if(!active(cancel)||!marker_tx(tx,m,&r,e)||!commit(&tx,e))goto done;
    if(ticket){*committed=ticket;ticket=NULL;}ok=true;
done:
    if(!ok&&vr_sau_runtime_current())fprintf(stderr,"SAU publication finalization held at %s\n",phase);
    vr_sau_worker_refresh_commit_free(ticket);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return ok?true:hold(e,"SAU observed receipt transaction could not be confirmed");
}

bool vr_sau_worker_finish_observed_draft(vr_db_pool *db,const char *m,
    vr_sau_worker_claim_proof *p,vr_sau_worker_observer observer,void *context,
    const atomic_bool *cancel,vr_error *e){
    return finish_impl(db,m,p,observer,context,NULL,NULL,NULL,cancel,e);
}
bool vr_sau_worker_started_snapshot_draft(vr_sau_worker_claim_proof *p,vr_sau_worker_claim_view *out,const char **started,vr_error *e){
    if(!refresh_registry_authority()||!enabled()||!p||!p->marked||!out||!started||!p->started_at[0])
        return hold(e,"SAU process started snapshot not qualified");
    *out=view(p);*started=p->started_at;return true;
}
bool vr_sau_worker_finish_with_refresh_draft(vr_db_pool *db,const char *m,vr_sau_worker_claim_proof *p,
    vr_sau_worker_observer observer,void *context,vr_sau_refresh_write_hook refresh,void *refresh_context,
    vr_sau_refresh_commit_proof **committed,const atomic_bool *cancel,vr_error *e){
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
    if(refresh_registry_authority()&&refresh&&committed&&!*committed)return finish_impl(db,m,p,observer,context,refresh,refresh_context,committed,cancel,e);
#else
    (void)db;(void)m;(void)p;(void)observer;(void)context;(void)refresh;(void)refresh_context;(void)committed;(void)cancel;
#endif
    return hold(e,"SAU process refresh registry authority unavailable");
}

bool vr_sau_worker_consume_refresh_commit_draft(vr_sau_refresh_commit_proof *t,const vr_sau_worker_claim_view *v,const char *started,vr_error *e){
    if(!refresh_registry_authority()||!t||!v||!v->work||!started||t->consumed)return hold(e,"SAU refreshed commit proof not qualified");
    const vr_sau_draft_work *a=&t->work,*b=v->work;
    if(strcmp(a->task,b->task)||strcmp(a->job,b->job)||strcmp(a->event,b->event)||strcmp(a->account,b->account)||
       strcmp(a->platform,b->platform)||strcmp(a->batch,b->batch)||strcmp(a->owner,b->owner)||strcmp(a->key,b->key)||
       strcmp(a->generation,b->generation)||strcmp(t->started,started)||strcmp(t->metadata,v->metadata_sha256)||
       strcmp(t->name,v->account_name_sha256)||strcmp(t->old_credential,v->stored_credential_sha256)||
       strcmp(t->rotation,v->rotated_at?v->rotated_at:""))return hold(e,"SAU refreshed commit identity changed");
    t->consumed=true;return true;
}
