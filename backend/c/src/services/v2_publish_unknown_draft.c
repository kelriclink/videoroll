#include "videoroll/v2_publish_unknown_draft.h"
#include "videoroll/v2_workflow_read.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>

#define EXT_MAX 65536U
#define SNAPSHOT_MAX (4U*1024U*1024U)

struct vr_v2_publish_unknown_owner {
    vr_db_pool *db;
    const atomic_bool *cancel;
    char job_id[37], system_id[32], marker[128];
    const char *expected_evidence, *expected_external;
    size_t evidence_len, external_len;
    bool accepted, private_db, sole_client, used, attempt_active, commit_acknowledged;
    char flow_id[37], task_id[37], event_id[37];
    char *evidence, *external_id, *flow_before, *job_before, *task_before;
};
static vr_v2_publish_unknown_owner *registered = NULL;

static bool uuid(const char *input, char out[37]) {
    if (!input || strlen(input)!=36U) return false;
    for (size_t i=0;i<36U;++i) {
        char c=input[i];
        if (i==8U||i==13U||i==18U||i==23U) {if(c!='-')return false;}
        else if(c>='A'&&c<='F') c=(char)(c+'a'-'A');
        else if(!((c>='a'&&c<='f')||(c>='0'&&c<='9')))return false;
        out[i]=c;
    }
    out[36]='\0';return true;
}
/* Rust str::trim uses Unicode White_Space, count is Unicode scalar count,
 * not UTF-8 bytes. Keep the original untrimmed string for event evidence. */
static bool scalar_counts(const char *s,size_t n,size_t *total,size_t *trimmed) {
    if(!s||n>INT32_MAX)return false;
    int32_t i=0;size_t count=0,first=0,last=0;
    while(i<(int32_t)n) {
        UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0)return false;
        ++count;
        if(!u_isUWhiteSpace(cp)){if(first==0U)first=count;last=count;}
    }
    *total=count;*trimmed=first==0U?0U:last-first+1U;
    return true;
}
static bool req_equal(const char *a,size_t n,const char *b,size_t m) {
    return n==m&&((a==NULL&&b==NULL&&n==0U)||(a&&b&&!memcmp(a,b,n)));
}
static bool auth(vr_db_pool *db,const vr_v2_publish_unknown_owner *a,const char *id,
                 const atomic_bool *cancel) {
    return a&&a==registered&&db&&a->db==db&&cancel&&a->cancel==cancel&&
        !atomic_load(cancel)&&a->private_db&&a->sole_client&&
        memchr(a->job_id,0,sizeof(a->job_id))&&!strcmp(a->job_id,id)&&
        memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&
        memchr(a->marker,0,sizeof(a->marker))&&a->marker[0];
}
static bool rows(const vr_db_result *r,size_t n,size_t cols) {
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==n&&
        vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,
                    bool exactly_one,vr_error *e) {
    vr_db_result *r=NULL;unsigned long count=0;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&r&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND&&
        (!exactly_one||(vr_db_result_affected_rows(r,&count)&&count==1UL));
    vr_db_result_free(r);return ok;
}
static bool predicate(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e) {
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&rows(r,1,1)?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_publish_unknown_owner *a,vr_error *e) {
    return predicate(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b225.synthetic.publish_unknown' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid())",
        2,(const char *const[]){a->system_id,a->marker},e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,const vr_v2_publish_unknown_owner *a,
                  const char *id,const atomic_bool *cancel,bool ro,vr_error *e) {
    return auth(db,a,id,cancel)&&vr_db_transaction_begin(db,tx,e)&&
        (!ro||command(*tx,"SET TRANSACTION READ ONLY",0,NULL,false,e))&&
        command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,false,e)&&
        command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,false,e)&&
        identity(*tx,a,e)&&auth(db,a,id,cancel);
}
static bool fence(vr_db_pool *db,const vr_v2_publish_unknown_owner *a,const char *id,
                  const atomic_bool *cancel,vr_error *e) {
    vr_db_transaction *tx=NULL;bool ok=begin(db,&tx,a,id,cancel,true,e);
    if(tx)vr_db_transaction_rollback(tx);
    return ok&&auth(db,a,id,cancel);
}
static char *copy(const char *s,size_t n) {
    if(!s)return NULL;
    char *v=malloc(n+1U);if(v){memcpy(v,s,n);v[n]='\0';}return v;
}
static char *snapshot(vr_db_result *r,size_t col) {
    size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);
    return v&&n&&n<=SNAPSHOT_MAX?copy(v,n):NULL;
}
static void clear_copies(vr_v2_publish_unknown_owner *a) {
    free(a->evidence);free(a->external_id);free(a->flow_before);free(a->job_before);free(a->task_before);
    a->evidence=NULL;a->external_id=NULL;a->flow_before=NULL;a->job_before=NULL;a->task_before=NULL;
}
static unsigned int fail(vr_error *e,unsigned int status,vr_error_code code,const char *message) {
    vr_error_set(e,code,"%s",message);return status;
}

unsigned int vr_v2_publish_unknown_resolve_draft(
    vr_db_pool *db,vr_v2_publish_unknown_owner *a,const char *job_id,
    bool accepted,const char *external_id,size_t external_len,
    const char *evidence,size_t evidence_len,const atomic_bool *cancel,
    vr_v2_publish_unknown_outcome *outcome,char **response,size_t *response_length,vr_error *e) {
    char id[37],flow[37],task[37],event[37];
    char *prepared=NULL;size_t prepared_len=0,total=0,trimmed=0;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    const char *v,*state,*ticket;unsigned int status=500U;
    if(!e)return 500U;
    if(!outcome||*outcome!=VR_V2_PUBLISH_UNKNOWN_HELD||!response||*response||!response_length||*response_length)
        return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"publish unknown output is not empty");
    if(!uuid(job_id,id))return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"invalid publish job UUID");
    if(!auth(db,a,id,cancel)||a->used||a->attempt_active||a->evidence||a->external_id||
        a->flow_before||a->job_before||a->task_before||a->accepted!=accepted||
        !req_equal(evidence,evidence_len,a->expected_evidence,a->evidence_len)||
        !req_equal(external_id,external_len,a->expected_external,a->external_len))
        return fail(e,501U,VR_ERROR_UNAVAILABLE,"publish unknown authority is held");
    a->used=true;*outcome=VR_V2_PUBLISH_UNKNOWN_PREWRITE;
    if(evidence_len>16000U||!scalar_counts(evidence,evidence_len,&total,&trimmed)||trimmed<12U||total>4000U)
        return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"verification evidence must contain 12–4000 characters");
    if(accepted&&(!external_id||external_len<6U||external_len>200U))
        return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"confirmed publish requires a platform archive ID");
    if((!external_id&&external_len)||external_len>EXT_MAX||
        (external_id&&(!scalar_counts(external_id,external_len,&total,&trimmed)||memchr(external_id,0,external_len)))||
        memchr(evidence,0,evidence_len))goto held;
    if(!begin(db,&tx,a,id,cancel,false,e))goto held;

    /* Original Scheduler::resolve_unknown_publish: peek original job,
     * reject nonpublish; lock task, workflow, then job. */
    if(!vr_db_transaction_query(tx,"SELECT workflow_id::text,task_id::text,stage,generation::text,operation_key FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){id},&r,e))goto done;
    if(rows(r,0,5)){status=fail(e,404U,VR_ERROR_NOT_FOUND,"publish job not found");goto done;}
    if(!rows(r,1,5)||!uuid(vr_db_result_value(r,0,0,NULL),flow)||!uuid(vr_db_result_value(r,0,1,NULL),task)||
        !(v=vr_db_result_value(r,0,2,NULL))||!vr_db_result_value(r,0,3,NULL)||!vr_db_result_value(r,0,4,NULL))goto done;
    if(strcmp(v,"publish")){status=fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"only an uncertain publish job can be reconciled");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){task},&r,e)||!rows(r,1,1))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){flow},&r,e)||
        !rows(r,1,1)||!(state=vr_db_result_value(r,0,0,NULL)))goto done;
    bool flow_unknown=!strcmp(state,"unknown");
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){id},&r,e)||
        !rows(r,1,1)||!(state=vr_db_result_value(r,0,0,NULL)))goto done;
    bool job_unknown=!strcmp(state,"unknown");
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT COALESCE(external_ticket LIKE 'native-batch:%',false) FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){id},&r,e)||!rows(r,1,1)||!(ticket=vr_db_result_value(r,0,0,NULL)))goto done;
    if(!strcmp(ticket,"t")){status=fail(e,409U,VR_ERROR_CONFLICT,"resolve individual original publication receipts instead");goto done;}
    if(strcmp(ticket,"f"))goto done;
    if(!flow_unknown||!job_unknown){status=fail(e,409U,VR_ERROR_CONFLICT,"publish is not in UNKNOWN state");goto done;}
    vr_db_result_free(r);r=NULL;
    /* A receipt is never synthesized. Acceptance needs full settlement,
     * including linked original Bilibili ownership and parallel dubbing. */
    if(accepted)goto held;
    if(!auth(db,a,id,cancel)||!identity(tx,a,e))goto held;

    /* Private preimages verify every untouched physical field. No extra
     * mutation or locking beyond original order; one generated event ID. */
    if(!vr_db_transaction_query(tx,
        "SELECT CASE WHEN octet_length((to_jsonb(w)-'state'-'error_message'-'current_stage'-'updated_at')::text)<=4194304"
        " THEN (to_jsonb(w)-'state'-'error_message'-'current_stage'-'updated_at')::text END,"
        " CASE WHEN octet_length((to_jsonb(j)-'status'-'attempt_count'-'lease_token'-'lease_until'-'available_at'-'last_error'-'updated_at')::text)<=4194304"
        " THEN (to_jsonb(j)-'status'-'attempt_count'-'lease_token'-'lease_until'-'available_at'-'last_error'-'updated_at')::text END,"
        " CASE WHEN octet_length(to_jsonb(t)::text)<=4194304 THEN to_jsonb(t)::text END,gen_random_uuid()::text"
        " FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.id=$1::uuid AND w.id=$2::uuid AND t.id=$3::uuid AND w.task_id=t.id AND j.stage='publish'"
        " AND j.status='unknown' AND w.state='unknown' AND j.runtime_engine='rust-v2' AND w.engine='rust-v2'",
        3,(const char *const[]){id,flow,task},&r,e)||!rows(r,1,4)||
        !uuid(vr_db_result_value(r,0,3,NULL),event))goto held;
    a->flow_before=snapshot(r,0);a->job_before=snapshot(r,1);a->task_before=snapshot(r,2);
    a->evidence=copy(evidence,evidence_len);a->external_id=copy(external_id,external_len);
    if(!a->flow_before||!a->job_before||!a->task_before||!a->evidence||(external_id&&!a->external_id))goto held;
    vr_db_result_free(r);r=NULL;
    if(!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
    memcpy(a->flow_id,flow,37U);memcpy(a->task_id,task,37U);memcpy(a->event_id,event,37U);
    a->attempt_active=true;*outcome=VR_V2_PUBLISH_UNKNOWN_ROLLBACK_UNCONFIRMED;

    /* Keep exact Rust sequence: flow running, manual event, reset job,
     * flow publish cursor. No task or provider write and no real retry. */
    if(!command(tx,"UPDATE vr2_workflows SET state='running',last_error=NULL,updated_at=now() WHERE id=$1::uuid",
        1,(const char *const[]){flow},true,e)||!auth(db,a,id,cancel)||!identity(tx,a,e)||
        !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES($3::uuid,$1::uuid,$2::uuid,'publish.manually_reconciled',jsonb_build_object('accepted',false,'external_id',$4::text,'evidence',$5::text))",
        5,(const char *const[]){flow,id,event,a->external_id,a->evidence},true,e)||!auth(db,a,id,cancel)||!identity(tx,a,e)||
        !command(tx,"UPDATE vr2_jobs SET state='pending',attempts=0,lease_token=NULL,lease_until=NULL,available_at=now(),last_error=NULL,updated_at=now() WHERE id=$1::uuid",
        1,(const char *const[]){id},true,e)||!auth(db,a,id,cancel)||!identity(tx,a,e)||
        !command(tx,"UPDATE vr2_workflows SET current_stage='publish',updated_at=now() WHERE id=$1::uuid",
        1,(const char *const[]){flow},true,e))goto held;
    if(!predicate(tx,
        "SELECT EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.id=$2::uuid AND w.task_id=$3::uuid"
        " AND w.state='running' AND w.error_message IS NULL AND w.current_stage='publish' AND w.updated_at=now()"
        " AND to_jsonb(w)-'state'-'error_message'-'current_stage'-'updated_at'=$4::jsonb)"
        " AND EXISTS(SELECT 1 FROM operation_inbox j WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid"
        " AND j.status='pending' AND j.attempt_count=0 AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND j.available_at=now() AND j.last_error IS NULL AND j.updated_at=now()"
        " AND to_jsonb(j)-'status'-'attempt_count'-'lease_token'-'lease_until'-'available_at'-'last_error'-'updated_at'=$5::jsonb)"
        " AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=$3::uuid AND to_jsonb(t)=$6::jsonb)"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$7::uuid AND workflow_id=$2::uuid AND job_id=$1::uuid"
        " AND kind='publish.manually_reconciled' AND details=jsonb_build_object('accepted',false,'external_id',$8::text,'evidence',$9::text))",
        9,(const char *const[]){id,flow,task,a->flow_before,a->job_before,a->task_before,event,a->external_id,a->evidence},e)||
        !identity(tx,a,e)||!auth(db,a,id,cancel))goto held;

    *outcome=VR_V2_PUBLISH_UNKNOWN_COMMIT_UNKNOWN;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto held;}
    tx=NULL;a->commit_acknowledged=true;*outcome=VR_V2_PUBLISH_UNKNOWN_COMMITTED_READBACK_HELD;
    if(!fence(db,a,id,cancel,e))goto held;
    status=vr_v2_workflow_read(db,flow,true,&prepared,&prepared_len,e);
    vr_error fence_error;
    if(!fence(db,a,id,cancel,&fence_error))goto held;
    if(status==200U&&prepared&&prepared_len){
        *response=prepared;prepared=NULL;*response_length=prepared_len;
        *outcome=VR_V2_PUBLISH_UNKNOWN_COMMITTED;a->attempt_active=false;clear_copies(a);vr_error_clear(e);
    }else if(status==404U)vr_error_set(e,VR_ERROR_NOT_FOUND,"workflow %s",flow);
    else if(status==200U)goto held;
    goto done;
held:
    status=fail(e,503U,VR_ERROR_UNAVAILABLE,"native publish reconciliation held; inspect retained outcome");
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);free(prepared);
    if(!a->attempt_active)clear_copies(a);
    return status;
}
