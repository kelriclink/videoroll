#define _GNU_SOURCE
#include "videoroll/v2_workflow_pause_draft.h"
#include "videoroll/agent_verification.h"
#include "workflow_pause_sql.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#define PROOF_LIMIT (256U*1024U)
#define ROW_LIMIT 1024U
#define FRAME_LIMIT (4U*1024U*1024U)
struct vr_v2_pause_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],raw_id[64],workflow_id[37],task_id[37];
    bool authenticated,private_db,private_namespaces,exclusive_db,consumed,tainted;
    bool attempted,commit_ack,rollback_unconfirmed;
    char event_id[37],event_clock[128],expected_flow[65];
    char expected_render[PROOF_LIMIT+1U],expected_subtitle[PROOF_LIMIT+1U];
    unsigned long render_count,subtitle_count;
};
static vr_v2_pause_owner *registered=NULL;
/* No constructor or caller; the numeric gate is absent in all targets. */
static bool authority(const vr_v2_pause_owner *o,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_V2_WORKFLOW_PAUSE) && VR_ENABLE_QUALIFIED_V2_WORKFLOW_PAUSE == 1
    struct stat m,n;
    return o&&o==registered&&!o->tainted&&o->db==db&&o->pid==getpid()&&o->tid==(pid_t)syscall(SYS_gettid)&&
        o->authenticated&&o->private_db&&o->private_namespaces&&o->exclusive_db&&
        memchr(o->system_id,0,sizeof(o->system_id))&&o->system_id[0]&&memchr(o->marker,0,sizeof(o->marker))&&o->marker[0]&&
        memchr(o->raw_id,0,sizeof(o->raw_id))&&memchr(o->workflow_id,0,sizeof(o->workflow_id))&&memchr(o->task_id,0,sizeof(o->task_id))&&
        !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==o->mnt_dev&&m.st_ino==o->mnt_ino&&n.st_dev==o->net_dev&&n.st_ino==o->net_ino;
#else
    (void)o;(void)db;(void)registered;return false;
#endif
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static int fail(vr_error *e,int n,const char *msg){
    vr_error_set(e,n==400?VR_ERROR_INVALID_ARGUMENT:n==404?VR_ERROR_NOT_FOUND:n==409?VR_ERROR_CONFLICT:n==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return n;
}
static bool uuid(const char *input,char out[37]){
    unsigned char bytes[16];static const char hex[]="0123456789abcdef";
    if(!input||strnlen(input,64U)==64U||!vr_agent_uuid_parse(input,strlen(input),bytes))return false;
    size_t n=0;for(size_t i=0;i<16U;i++){if(i==4U||i==6U||i==8U||i==10U)out[n++]='-';out[n++]=hex[bytes[i]>>4U];out[n++]=hex[bytes[i]&15U];}
    out[n]=0;return true;
}
static bool copy(const vr_db_result *r,size_t column,char *out,size_t cap){
    size_t n=0;const char *s=vr_db_result_rows(r)==1?vr_db_result_value(r,0,column,&n):NULL;
    if(!s||!n||n>=cap||memchr(s,0,n))return false;memcpy(out,s,n);out[n]=0;return true;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_pause_owner *o,vr_error *e){
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b224.synthetic.pause' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,(const char *const[]){o->system_id,o->marker},e);
}
static bool begin(vr_db_pool *db,const vr_v2_pause_owner *o,vr_db_transaction **tx,bool readonly,vr_error *e){
    return authority(o,db)&&vr_db_transaction_begin(db,tx,e)&&
        command(*tx,readonly?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",0,NULL,e)&&
        command(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,e)&&
        command(*tx,"SET LOCAL lock_timeout='1s'",0,NULL,e)&&
        command(*tx,"SET LOCAL TIME ZONE 'UTC'",0,NULL,e)&&
        command(*tx,"SET LOCAL search_path=public,pg_catalog",0,NULL,e)&&identity(*tx,o,e);
}
static bool current(vr_db_transaction *tx,const vr_v2_pause_owner *o,const atomic_bool *c,vr_error *e){
    return alive(c)&&authority(o,o->db)&&identity(tx,o,e);
}
/* Compute proof over the exact affected physical row including unchanged
 * identity/lease/fence fields, but return only ID+SHA256, never credential
 * or media data. The same predicate macros serve existing pause updates. */
#define HASH(expr) "encode(sha256(convert_to((" expr ")::text,'UTF8')),'hex')"
#define PROOF_RENDER "to_jsonb(e)||jsonb_build_object('state','paused','lease_until',CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END,'error_message','workflow paused','finished_at',NULL,'updated_at',now())"
#define PROOF_SUBTITLE "to_jsonb(s)||jsonb_build_object('status','queued','lease_owner',NULL,'lease_until',NULL,'updated_at',now())"
#define PROOF_END " SELECT count(*)::text,CASE WHEN count(*)<=1024 AND COALESCE(bool_and(bytes<=1048576),true) THEN COALESCE(jsonb_agg(jsonb_build_object('id',id,'sha',sha) ORDER BY id),'[]'::jsonb)::text END FROM selected"
static const char render_expect[]="WITH selected AS MATERIALIZED (SELECT DISTINCT e.id," HASH(PROOF_RENDER) " AS sha,octet_length(to_jsonb(e)::text) AS bytes"
    " FROM render_executions e,operation_inbox j,pipeline_runs w,tasks t" VR_PAUSE_RENDER_WHERE " LIMIT 1025)" PROOF_END;
static const char subtitle_expect[]="WITH selected AS MATERIALIZED (SELECT DISTINCT s.id," HASH(PROOF_SUBTITLE) " AS sha,octet_length(to_jsonb(s)::text) AS bytes"
    " FROM subtitle_jobs s,vr2_jobs j" VR_PAUSE_SUBTITLE_WHERE " LIMIT 1025)" PROOF_END;
static bool snapshot(vr_db_transaction *tx,const char *sql,const char *flow,char *out,unsigned long *count,vr_error *e){
    vr_db_result *r=NULL;char n[24];
    bool ok=vr_db_transaction_query(tx,sql,1,&flow,&r,e)&&copy(r,0,n,sizeof(n))&&copy(r,1,out,PROOF_LIMIT+1U);
    if(ok){unsigned long k=0;for(const char *p=n;*p;p++){if(*p<'0'||*p>'9'||k>ROW_LIMIT){ok=false;break;}k=k*10U+(unsigned long)(*p-'0');}
        if(k>ROW_LIMIT)ok=false;else if(ok)*count=k;}
    vr_db_result_free(r);return ok;
}
static bool changed(vr_db_transaction *tx,const char *sql,const char *id,unsigned long expected,vr_error *e){
    vr_db_result *r=NULL;unsigned long count=0;bool ok=vr_db_transaction_query(tx,sql,1,&id,&r,e)&&vr_db_result_affected_rows(r,&count)&&count==expected;
    vr_db_result_free(r);return ok;
}
static bool proof(vr_db_transaction *tx,const vr_v2_pause_owner *o,vr_error *e){
    const char *p[]={o->expected_render,o->expected_subtitle,o->workflow_id,o->expected_flow,o->event_id,o->event_clock};
    return truth(tx,"SELECT NOT EXISTS(SELECT 1 FROM jsonb_to_recordset($1::jsonb) x(id uuid,sha text) LEFT JOIN render_executions e ON e.id=x.id"
        " WHERE e.id IS NULL OR " HASH("to_jsonb(e)") " IS DISTINCT FROM x.sha)"
        " AND NOT EXISTS(SELECT 1 FROM jsonb_to_recordset($2::jsonb) x(id uuid,sha text) LEFT JOIN subtitle_jobs s ON s.id=x.id"
        " WHERE s.id IS NULL OR " HASH("to_jsonb(s)") " IS DISTINCT FROM x.sha)"
        " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE id=$3::uuid AND " HASH("to_jsonb(w)") "=$4)"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$5::uuid AND workflow_id=$3::uuid AND job_id IS NULL"
        " AND kind='workflow.paused' AND details='{}'::jsonb AND created_at=$6::timestamptz)",6,p,e);
}
static bool close_ack(vr_db_transaction **tx,vr_v2_pause_owner *o,vr_error *e){
    if(!*tx)return true;vr_db_transaction *t=*tx;*tx=NULL;vr_error old={0};if(e)old=*e;
    if(vr_db_transaction_commit(t,e)){if(e)*e=old;return true;}
    o->tainted=true;return false;
}
int vr_v2_workflow_pause_draft(vr_db_pool *db,const vr_v2_pause_owner *a,const char *raw,
    const atomic_bool *cancel,vr_v2_pause_outcome *out,char **response,size_t *length,vr_error *e){
    if(!out||*out!=VR_V2_PAUSE_NO_ACK||!response||*response||!length||*length||!alive(cancel)||!authority(a,db)||a->consumed)return fail(e,503,"workflow pause owner not qualified");
    char flow[37],task[37],state[64];if(!uuid(raw,flow))return fail(e,400,"invalid workflow identifier");
    if(strcmp(raw,a->raw_id)||strcmp(flow,a->workflow_id))return fail(e,503,"workflow pause request not owned");
    vr_v2_pause_owner *o=registered;o->consumed=true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;size_t n=0;int code=503;
    if(!begin(db,a,&tx,false,e)||!vr_db_transaction_query(tx,"SELECT task_id::text FROM vr2_workflows WHERE id=$1::uuid",1,(const char *const[]){flow},&r,e))goto done;
    if(!vr_db_result_rows(r)){code=fail(e,404,"workflow not found");goto no_write;}
    if(!copy(r,0,task,sizeof(task))||strcmp(task,a->task_id))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){task},&r,e)||vr_db_result_rows(r)!=1)goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid AND external_ticket LIKE 'native-batch:%' AND state IN ('awaiting','unknown'))",1,(const char *const[]){flow},&r,e)||!copy(r,0,state,sizeof(state)))goto done;
    if(!strcmp(state,"t")){code=fail(e,409,"native batch publication already admitted; verify individual target receipts");goto no_write;}
    if(strcmp(state,"f"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state,task_id::text FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){flow},&r,e)||!copy(r,0,state,sizeof(state))||!copy(r,1,task,sizeof(task))||strcmp(task,o->task_id))goto done;
    if(strcmp(state,"running")&&strcmp(state,"paused")){vr_error_set(e,VR_ERROR_CONFLICT,"cannot pause workflow in state %s",state);code=409;goto no_write;}
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,render_jobs_lock_sql,1,(const char *const[]){flow},&r,e)||vr_db_result_rows(r)>ROW_LIMIT)goto done;
    vr_db_result_free(r);r=NULL;
    if(!snapshot(tx,render_expect,flow,o->expected_render,&o->render_count,e)||!snapshot(tx,subtitle_expect,flow,o->expected_subtitle,&o->subtitle_count,e)||
       !vr_db_transaction_query(tx,"SELECT " HASH("to_jsonb(w)||jsonb_build_object('state','paused','updated_at',now())") ",gen_random_uuid()::text,now()::text FROM vr2_workflows w WHERE id=$1::uuid",1,(const char *const[]){flow},&r,e)||
       !copy(r,0,o->expected_flow,sizeof(o->expected_flow))||!copy(r,1,o->event_id,sizeof(o->event_id))||!copy(r,2,o->event_clock,sizeof(o->event_clock))||!current(tx,o,cancel,e))goto done;
    vr_db_result_free(r);r=NULL;
    o->attempted=true;
    if(!changed(tx,pause_render_executions_sql,flow,o->render_count,e)||!current(tx,o,cancel,e)||
       !changed(tx,queue_subtitle_jobs_sql,flow,o->subtitle_count,e)||!current(tx,o,cancel,e)||
       !changed(tx,pause_workflow_sql,flow,1,e)||!current(tx,o,cancel,e)||
       !vr_db_transaction_query(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES($1::uuid,$2::uuid,NULL,'workflow.paused','{}'::jsonb)",2,(const char *const[]){o->event_id,flow},&r,e))goto done;
    unsigned long event_rows=0;if(!vr_db_result_affected_rows(r,&event_rows)||event_rows!=1||!proof(tx,o,e)||!current(tx,o,cancel,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!close_ack(&tx,o,e))goto done;
    o->commit_ack=true;*out=VR_V2_PAUSE_COMMITTED_HELD;
    if(!begin(db,a,&tx,true,e)||!proof(tx,o,e)||!current(tx,o,cancel,e)||
       !vr_db_transaction_query(tx,vr_workflow_detail_projection_sql(),1,(const char *const[]){flow},&r,e))goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL),*count=vr_db_result_value(r,0,1,NULL),*value=vr_db_result_value(r,0,2,&n);
    if(vr_db_result_rows(r)!=1||vr_db_result_columns(r)!=3||!severity||strcmp(severity,"0")||!count||strcmp(count,"1")||!value||!n||n>FRAME_LIMIT||memchr(value,0,n))goto done;
    prepared=malloc(n+1);if(!prepared)goto done;memcpy(prepared,value,n);prepared[n]=0;
    vr_db_result_free(r);r=NULL;
    if(!current(tx,o,cancel,e)||!close_ack(&tx,o,e)||!authority(a,db)||!alive(cancel))goto done;
    *response=prepared;*length=n;*out=VR_V2_PAUSE_COMMITTED;return 200;
no_write:
    vr_db_result_free(r);r=NULL;
    if(close_ack(&tx,o,e)&&authority(a,db)&&alive(cancel))return code;
    code=503;
done:
    vr_db_result_free(r);free(prepared);
    if(o->attempted&&!o->commit_ack){o->tainted=true;o->rollback_unconfirmed=tx!=NULL;*out=VR_V2_PAUSE_WRITE_UNKNOWN;}
    if(o->commit_ack)o->tainted=true;
    if(tx){o->tainted=true;vr_db_transaction_rollback(tx);}
    return fail(e,503,"workflow pause outcome or owner not qualified; no retry");
}
