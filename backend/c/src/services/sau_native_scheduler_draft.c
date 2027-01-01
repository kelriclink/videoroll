#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_scheduler_draft.h"
#include "videoroll/sau_publish_lifecycle_draft.h"
#include "sau_native_runtime.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
struct vr_sau_native_scheduler {
    vr_db_pool *db;const vr_config *cfg;
    vr_sau_native_scheduler_config settings;char marker[37];
    vr_sau_native_scheduler_operator op;void *runtime;
    atomic_bool busy;bool poisoned;
    int64_t not_before;
    vr_sau_login_process *login;vr_sau_check_process *check;
    vr_sau_process_bridge_retained *publish;
};
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_NATIVE_SCHEDULER) && VR_ENABLE_QUALIFIED_SAU_NATIVE_SCHEDULER == 1
    return vr_sau_runtime_current();
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;i++){char c=s[i];if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;
}
static bool distinct(const char *a,const char *b){
#ifdef VR_SAU_NATIVE_RUNTIME
    (void)a;(void)b;return vr_sau_runtime_current();
#else
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
#endif
}
static bool owned(vr_sau_native_scheduler *s,vr_error *e){
    return authority()&&s&&s->runtime&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&
        s->op.current_runtime(s->op.context,s->runtime,e);
}
static bool retained(vr_sau_native_scheduler *s){return s->poisoned||s->login||s->check||s->publish;}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){return vr_db_transaction_begin(db,tx,e)&&q(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);}
static bool commit(vr_db_transaction **tx,vr_error *e){vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);}
static bool recover_checks(vr_sau_native_scheduler *s,const atomic_bool *cancel,size_t *count,vr_error *e){
    *count=0;vr_db_result *rows=NULL;bool ok=false;
    if(!owned(s,e)||!active(cancel)||!vr_db_query_params(s->db,
        "SELECT id::text,request_json->>'account_id',attempt_count::text,lease_until::text,lease_owner"
        " FROM operation_inbox WHERE runtime_engine='rust-sau-check' AND status='processing' AND lease_until<=now() LIMIT 32",0,NULL,&rows,e))goto out;
    size_t n=vr_db_result_rows(rows);if(n>32)goto out;
    for(size_t i=0;i<n;i++){
        const char *id=vr_db_result_value(rows,i,0,NULL),*account=vr_db_result_value(rows,i,1,NULL),
            *attempt=vr_db_result_value(rows,i,2,NULL),*lease=vr_db_result_value(rows,i,3,NULL),*owner=vr_db_result_value(rows,i,4,NULL);
        /* Unknown historical owner or malformed identity is held, never
         * replaced with a new claim. A later reconciliation is required. */
        if(!owned(s,e)||!active(cancel)||!uuid(id)||!uuid(account)||!attempt||!lease||!owner||
            (strcmp(owner,"rust-sau-check")&&strcmp(owner,"c-sau-check")))goto out;
        vr_db_transaction *tx=NULL;vr_db_result *r=NULL;unsigned long changed=0,account_changed=0;bool step=false;
        if(begin(s->db,&tx,&r,e)&&q(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){account},&r,e)&&vr_db_result_rows(r)<=1&&
            q(tx,"UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"error\"}'::jsonb,"
            " last_error='SAU check interrupted; verify stale cookie file before retry',completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now()"
            " WHERE id=$1::uuid AND runtime_engine='rust-sau-check' AND status='processing' AND lease_owner=$5::text"
            " AND attempt_count=$2::integer AND lease_until=$3::timestamptz AND lease_until<=now() AND request_json->>'account_id'=$4",
            5,(const char *const[]){id,attempt,lease,account,owner},&r,e)&&vr_db_result_affected_rows(r,&changed)&&changed<=1){
            step=!changed||(q(tx,"UPDATE accounts SET check_state='error',last_checked_at=now(),"
                " last_check_message='SAU check interrupted; verify stale cookie file before retry' WHERE id=$1::uuid AND check_state='checking'",
                1,(const char *const[]){account},&r,e)&&vr_db_result_affected_rows(r,&account_changed)&&account_changed<=1);
            if(step&&owned(s,e)&&active(cancel)){step=commit(&tx,e);if(!step)s->poisoned=true;}else step=false;
        }
        vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
        if(!step)goto out;*count+=(size_t)changed;
    }ok=true;
out:vr_db_result_free(rows);return ok;
}
static bool recover_logins(vr_sau_native_scheduler *s,const atomic_bool *cancel,size_t *count,vr_error *e){
    *count=0;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;unsigned long changed=0;
    if(!owned(s,e)||!active(cancel)||!begin(s->db,&tx,&r,e))goto out;
    /* The original bulk expiry applies even when login is disabled. Reject
     * foreign or malformed owner, without deleting any stale cookie. */
    if(!q(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status='processing'"
        " AND lease_until<=now() AND lease_owner IS DISTINCT FROM 'rust-sau-login')",0,NULL,&r,e)||vr_db_result_rows(r)!=1||
        !vr_db_result_value(r,0,0,NULL)||strcmp(vr_db_result_value(r,0,0,NULL),"f"))goto out;
    if(!q(tx,"UPDATE operation_inbox SET status='completed',result_json=CASE WHEN result_json->>'state'='canceling'"
        " THEN '{\"state\":\"canceled\",\"message\":\"login canceled\"}'::jsonb"
        " ELSE '{\"state\":\"failed\",\"message\":\"browser login interrupted; verify stale cookie file before retry\"}'::jsonb END,"
        " completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL WHERE runtime_engine='rust-sau-login'"
        " AND lease_owner='rust-sau-login' AND status='processing' AND lease_until<=now()",0,NULL,&r,e)||
        !vr_db_result_affected_rows(r,&changed)||!owned(s,e)||!active(cancel))goto out;
    ok=commit(&tx,e);if(!ok)s->poisoned=true;if(ok)*count=(size_t)changed;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static int64_t ms(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?(int64_t)t.tv_sec*1000+t.tv_nsec/1000000:-1;}
bool vr_sau_native_scheduler_new_draft(vr_db_pool *db,const vr_config *cfg,
    const vr_sau_native_scheduler_config *settings,const vr_sau_native_scheduler_operator *op,
    vr_sau_native_scheduler **out,vr_error *e){
    if(!out||*out||!authority()||!db||!cfg||!settings||!settings->check_enabled||!uuid(settings->marker)||
        (settings->publish_enabled&&(!settings->publish_timeout_seconds||settings->publish_timeout_seconds>14400U))||
        !op||!op->claim_runtime||!op->current_runtime||!op->release_runtime)return false;
    vr_sau_native_scheduler *s=calloc(1,sizeof(*s));if(!s)return false;
    atomic_init(&s->busy,false);s->db=db;s->cfg=cfg;s->op=*op;s->settings=*settings;
    memcpy(s->marker,settings->marker,37U);s->settings.marker=s->marker;
    if(!s->op.claim_runtime(s->op.context,&s->runtime,e)||!owned(s,e)){
        s->poisoned=true;*out=s;return false; /* retain even ambiguous partial ownership */
    }
    *out=s;return true;
}
vr_sau_native_scheduler_receipt vr_sau_native_scheduler_tick_draft(vr_sau_native_scheduler *s,const atomic_bool *cancel,vr_error *e){
    vr_sau_native_scheduler_receipt r={.result=VR_SAU_SCHED_HELD,.wait_ms=0};
    if(!authority()||!s||atomic_exchange(&s->busy,true))return r;
    vr_error hidden={0};if(e)vr_error_set(e,VR_ERROR_CONFLICT,"SAU scheduler private outcome not qualified");e=&hidden;
    if(retained(s)){r.result=VR_SAU_SCHED_RETAINED;goto done;}
    if(!active(cancel)||!owned(s,e)){s->poisoned=true;r.result=VR_SAU_SCHED_RETAINED;goto done;}
    int64_t now=ms();if(now<0){s->poisoned=true;r.result=VR_SAU_SCHED_RETAINED;goto done;}
    if(now<s->not_before){int64_t delta=s->not_before-now;r.result=VR_SAU_SCHED_IDLE;r.wait_ms=(unsigned)(delta>500?500:delta);goto done;}
    if(!recover_checks(s,cancel,&r.expired_checks,e)||!recover_logins(s,cancel,&r.expired_logins,e))goto retry;
    if(s->settings.login_enabled){
        if(!owned(s,e)||!active(cancel))goto retain;
        vr_sau_login_process_result got=vr_sau_login_process_tick_draft(s->db,&s->op.login,cancel,&s->login,e);
        if(s->login||got==VR_LOGIN_PROCESS_UNKNOWN_RETAINED||got==VR_LOGIN_PROCESS_SETTLED_RETAINED)goto retain;
        if(got==VR_LOGIN_PROCESS_SETTLED){r.result=VR_SAU_SCHED_WORK;goto verify;}
        if(got!=VR_LOGIN_PROCESS_EMPTY)goto retry;
    }
    if(!owned(s,e)||!active(cancel))goto retain;
    vr_sau_check_process_result check=vr_sau_check_process_tick_draft(s->db,&s->op.check,cancel,&s->check,e);
    if(s->check||check==VR_SAU_CHECK_UNKNOWN_RETAINED||check==VR_SAU_CHECK_SETTLED_RETAINED)goto retain;
    if(check==VR_SAU_CHECK_SETTLED){r.result=VR_SAU_SCHED_WORK;goto verify;}
    /* Rust claim returns None after an ineligible skip; native publish still
     * gets its turn during this same loop iteration. */
    if(check==VR_SAU_CHECK_SKIPPED)r.skipped_check=true;
    else if(check!=VR_SAU_CHECK_EMPTY)goto retry;
    if(s->settings.publish_enabled){
        if(!owned(s,e)||!active(cancel))goto retain;
        /* Same original recover_acknowledgements then expire three-ledger
         * owners, no platform calls or lease replay. */
        if(!vr_sau_publish_recover_ack_draft(s->db,s->marker,cancel,&r.publish_ack,e)||
            !vr_sau_publish_recover_expired_draft(s->db,s->marker,cancel,&r.publish_expired,e))goto retain;
        if(!owned(s,e)||!active(cancel))goto retain;
        vr_sau_process_bridge_result publish=vr_sau_process_claim_bridge_draft(s->db,s->cfg,s->marker,
            s->settings.publish_timeout_seconds,&s->op.publish,cancel,&s->publish,e);
        if(s->publish||publish==VR_SAU_BRIDGE_UNKNOWN_RETAINED||publish==VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED)goto retain;
        if(publish==VR_SAU_BRIDGE_ACK||publish==VR_SAU_BRIDGE_BEFORE_SETTLED||publish==VR_SAU_BRIDGE_OBSERVED_SETTLED){r.result=VR_SAU_SCHED_WORK;goto verify;}
        if(publish!=VR_SAU_BRIDGE_EMPTY)goto retry;
    }
    r.result=VR_SAU_SCHED_IDLE;goto delay;
verify:
    if(!owned(s,e)||!active(cancel))goto retain;
    s->not_before=0;goto done;
retry:
    if(retained(s)||!owned(s,e)||!active(cancel))goto retain;
    r.result=VR_SAU_SCHED_RETRY;
delay:
    now=ms();if(now<0||now>INT64_MAX-500)goto retain;s->not_before=now+500;r.wait_ms=500;goto done;
retain:
    s->poisoned=true;r.result=VR_SAU_SCHED_RETAINED;r.wait_ms=0;
done:atomic_store(&s->busy,false);return r;
}
bool vr_sau_native_scheduler_close_draft(vr_sau_native_scheduler **ref,vr_error *e){
    if(!ref||!*ref||!authority())return false;
    vr_sau_native_scheduler *s=*ref;if(atomic_exchange(&s->busy,true))return false;
    if(retained(s)||!owned(s,e)||!s->op.release_runtime(s->op.context,s->runtime,e)){s->poisoned=true;atomic_store(&s->busy,false);return false;}
    s->runtime=NULL;*ref=NULL;free(s);return true;
}
