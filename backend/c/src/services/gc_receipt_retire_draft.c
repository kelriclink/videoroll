#define _GNU_SOURCE
#include "videoroll/gc_receipt_retire_draft.h"
#include "videoroll/terminal_native.h"
#include "videoroll/agent_verification.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
/* Private registry GC transaction authority. This is not the manual B179
 * scope (manual intentionally rejects attached renders) and not B191
 * scheduler cleanup admission. No constructor/registration/route exists.
 * Future actual GC owner must retain exact staged file and rollback journal,
 * exclusive maintenance DB/root and transaction ownership. */
struct vr_gc_receipt_authority {
    vr_db_pool *db;vr_db_transaction *tx;
    pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char task[37],key[1025],lease[80],system_id[32],marker[128];
    int64_t failed_retention_seconds;
    bool exclusive_db,producers_stopped,private_mount_no_routes;
    const void *owned_staged_object; /* not request supplied; future GC owner */
    bool tainted,entered;
};
static vr_gc_receipt_authority *registered=NULL;
static bool fail(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool current_owner(const vr_gc_receipt_authority *a,vr_db_pool *db,vr_db_transaction *tx){
#if defined(VR_ENABLE_QUALIFIED_GC_RECEIPT_RETIRE) && VR_ENABLE_QUALIFIED_GC_RECEIPT_RETIRE == 1
    struct stat m,n;char owner[37];unsigned char id[16];
    return a&&a==registered&&!a->tainted&&a->db==db&&a->tx==tx&&db&&tx&&
       a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&a->exclusive_db&&a->producers_stopped&&
       a->private_mount_no_routes&&a->owned_staged_object&&
       memchr(a->task,0,sizeof(a->task))&&strlen(a->task)==36U&&vr_agent_uuid_parse(a->task,36U,id)&&
       memchr(a->key,0,sizeof(a->key))&&vr_terminal_native_key_task(a->key,strlen(a->key),owner)&&!strcmp(owner,a->task)&&
       memchr(a->lease,0,sizeof(a->lease))&&a->lease[0]&&memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&
       memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&a->failed_retention_seconds>=3600&&a->failed_retention_seconds<=315360000&&
       !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)tx;(void)registered;return false;
#endif
}
static bool authority(const vr_gc_receipt_authority *a,vr_db_pool *db,vr_db_transaction *tx){return current_owner(a,db,tx)&&!a->entered;}
static bool alive(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok;
}
static const char sole_sql[]="SELECT NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database()) AND backend_type='client backend' AND pid<>pg_backend_pid())";
static const char physical_sql[]="SELECT count(*)=15 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public' AND c.relkind IN ('r','p')"
    " AND c.relname IN ('tasks','assets','subtitles','render_executions','operation_inbox','pipeline_runs','storage_objects','storage_object_refs','app_settings','publish_batches','playout_asset_links','dubbing_jobs','publish_jobs','render_jobs','subtitle_jobs')";
static const char blockers_sql[]="SELECT NOT ("
    " EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text IN ('draft','submitting','unknown') OR (state::text='submitted'"
    " AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false' AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2'"
    " AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
    " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid AND (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
    " OR (status IN ('paused','preview_ready','needs_review') AND updated_at>now()-interval '7 days')))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
    " AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string' AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid AND state NOT IN ('submitted','published','failed')))";
static const char batches_sql[]=
    "WITH batches AS MATERIALIZED (SELECT id,state,expected_targets,finished_at,created_at"
    " FROM publish_batches WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC LIMIT 4097),"
    " safe AS MATERIALIZED (SELECT *,CASE WHEN jsonb_typeof(expected_targets)='array'"
    " AND octet_length(expected_targets::text)<=262144 THEN expected_targets ELSE '[]'::jsonb END AS arr"
    " FROM batches),"
    " targets AS MATERIALIZED (SELECT b.id,b.state,b.finished_at,b.created_at,"
    " CASE WHEN jsonb_typeof(t.v->'platform')='string' THEN t.v->>'platform' ELSE '' END AS platform,"
    " CASE WHEN jsonb_typeof(t.v->'account_id')='string' AND t.v->>'account_id'<>'' THEN t.v->>'account_id' ELSE 'default' END AS account,"
    " CASE WHEN jsonb_typeof(t.v->'key')='string' THEN t.v->>'key' ELSE '' END AS key"
    " FROM safe b CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_array_length(b.arr)<=64 THEN b.arr ELSE '[]'::jsonb END) t(v)),"
    " latest AS (SELECT DISTINCT ON (platform,account) id,state,finished_at FROM targets ORDER BY platform,account,created_at DESC,id DESC)"
    " SELECT (SELECT count(*) FROM batches)<=4096"
    " AND NOT EXISTS(SELECT 1 FROM safe WHERE jsonb_typeof(expected_targets) IS DISTINCT FROM 'array'"
    " OR octet_length(expected_targets::text)>262144 OR jsonb_array_length(arr)>64)"
    " AND NOT EXISTS(SELECT 1 FROM targets WHERE platform NOT IN ('bilibili','douyin','xiaohongshu','kuaishou')"
    " OR octet_length(account)>1024 OR (key<>'' AND key<>platform||':'||account))"
    " AND NOT EXISTS(SELECT 1 FROM targets GROUP BY id,platform,account HAVING count(*)>1)"
    " AND NOT EXISTS(SELECT 1 FROM latest WHERE state<>'succeeded' OR finished_at IS NULL"
    " OR NOT isfinite(finished_at) OR finished_at>clock_timestamp()-interval '24 hours')";


static const char receipt_rows_sql[]=
    "WITH attached AS MATERIALIZED (SELECT e.id,e.task_id,e.job_id,e.workflow_id,e.mode,e.runtime_engine,e.state,e.lease_until,e.finished_at,"
    " e.output_json,e.metrics,a.id AS asset_id,a.task_id AS asset_task,a.kind::text AS asset_kind,a.storage_key,"
    " jsonb_build_object('remote_execution_id',e.id,'asset_id',a.id,'storage_key',a.storage_key,'mode',e.mode,'remote_completed',true) AS expected"
    " FROM render_executions e JOIN assets a ON a.id=e.uploaded_asset_id WHERE a.storage_key=$1 ORDER BY e.id LIMIT 1001 FOR UPDATE OF e)"
    " SELECT id::text,asset_id::text,COALESCE(runtime_engine='rust-v2' AND state='completed' AND lease_until IS NULL AND finished_at IS NOT NULL"
    " AND isfinite(finished_at) AND task_id=$2::uuid AND asset_task=$2::uuid AND mode<>'noop'"
    " AND asset_kind=CASE WHEN mode='dub_burn_in' THEN 'video_dubbed' ELSE 'video_final' END"
    " AND (storage_key='v2/render/'||$2::uuid::text||'/remote-'||id::text||CASE WHEN mode='soft_sub' THEN '.mkv' ELSE '.mp4' END"
    " OR (mode='soft_sub' AND storage_key='v2/render/'||$2::uuid::text||'/remote-'||id::text||'.mp4'))"
    " AND job_id IS NOT NULL AND workflow_id IS NOT NULL AND output_json=expected AND jsonb_typeof(metrics)='object'"
    " AND EXISTS(SELECT 1 FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id WHERE j.id=attached.job_id"
    " AND j.task_id=$2::uuid AND j.workflow_id=attached.workflow_id AND j.runtime_engine='rust-v2'"
    " AND j.stage=CASE WHEN attached.mode='dub_burn_in' THEN 'dubbing' ELSE 'render' END AND j.external_ticket=attached.id::text"
    " AND j.status='succeeded' AND j.result_json=attached.expected AND j.lease_until IS NULL AND j.lease_owner IS NULL"
    " AND w.engine='rust-v2' AND w.task_id=$2::uuid AND w.state IN ('succeeded','failed','canceled')),false),"
    " CASE WHEN octet_length((metrics-'resource_retired')::text)<=2097152 AND"
    " (SELECT COALESCE(sum(octet_length((x.metrics-'resource_retired')::text)),0) FROM attached x)<=8388608 THEN (metrics-'resource_retired')::text END,"
    " job_id::text,workflow_id::text,mode,finished_at::text FROM attached ORDER BY id";
static const char post_receipt_sql[]=
    "WITH expected AS (SELECT jsonb_build_object('remote_execution_id',$1::uuid,'asset_id',$2::uuid,'storage_key',$3::text,'mode',$8::text,'remote_completed',true) AS value)"
    " SELECT EXISTS(SELECT 1 FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id JOIN pipeline_runs w ON w.id=e.workflow_id"
    " JOIN assets a ON a.id=$2::uuid CROSS JOIN expected"
    " WHERE e.id=$1::uuid AND e.uploaded_asset_id IS NULL AND e.task_id=$4::uuid AND e.job_id=$6::uuid AND e.workflow_id=$7::uuid"
    " AND e.mode=$8 AND e.runtime_engine='rust-v2' AND e.state='completed' AND e.lease_until IS NULL AND e.finished_at=$9::timestamptz"
    " AND e.output_json=expected.value AND jsonb_typeof(e.metrics)='object' AND e.metrics->'resource_retired'='true'::jsonb"
    " AND e.metrics-'resource_retired'=$5::jsonb AND a.task_id=$4::uuid AND a.storage_key=$3"
    " AND a.kind::text=CASE WHEN e.mode='dub_burn_in' THEN 'video_dubbed' ELSE 'video_final' END"
    " AND j.task_id=$4::uuid AND j.workflow_id=$7::uuid AND j.runtime_engine='rust-v2'"
    " AND j.stage=CASE WHEN e.mode='dub_burn_in' THEN 'dubbing' ELSE 'render' END AND j.external_ticket=e.id::text"
    " AND j.status='succeeded' AND j.result_json=expected.value AND j.lease_until IS NULL AND j.lease_owner IS NULL"
    " AND w.engine='rust-v2' AND w.task_id=$4::uuid AND w.state IN ('succeeded','failed','canceled'))";
static bool claim_current(vr_db_transaction *tx,const char *const p[],vr_error *e){
    return truth(tx,"SELECT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1 AND state='deleting' AND lease_until=$2::timestamptz"
      " AND lease_until>clock_timestamp() AND retain_until<=clock_timestamp()"
      " AND (manual_hold_until IS NULL OR manual_hold_until<=clock_timestamp()))",2,p,e);
}
static const char full_sql[]=
    "WITH typed AS (SELECT CASE WHEN jsonb_typeof(value_json->'asset_ttl_days')='number' AND value_json->>'asset_ttl_days' ~ '^-?[0-9]+$'"
    " THEN CASE WHEN (value_json->>'asset_ttl_days')::numeric BETWEEN -9223372036854775808::numeric AND 9223372036854775807::numeric"
    " THEN GREATEST(0::numeric,LEAST(3650::numeric,(value_json->>'asset_ttl_days')::numeric))::bigint ELSE 0 END ELSE 0 END AS days"
    " FROM app_settings WHERE key='storage.retention')"
    " SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND isfinite(updated_at) AND ("
    " (status::text='failed' AND updated_at<=now()-$2::bigint*interval '1 second') OR"
    " ((status::text='published' OR (status::text='canceled' AND stopped_status IS NULL))"
    " AND COALESCE((SELECT days FROM typed),0)>0 AND updated_at<=now()-(SELECT days FROM typed)*interval '1 day')))";
static bool identity(vr_db_transaction *tx,const vr_gc_receipt_authority *a,vr_error *e){
    const char *p[]={a->system_id,a->marker};
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b201.synthetic.gc' AND value_json=to_jsonb($2::text))",2,p,e);
}
bool vr_gc_retire_render_receipts_draft(vr_db_pool *db,vr_db_transaction *tx,const vr_gc_receipt_authority *a,
    const atomic_bool *cancel,vr_gc_receipt_outcome *out,vr_error *e){
    if(!out||*out!=VR_GC_RECEIPT_HELD||!alive(cancel)||!authority(a,db,tx))return fail(e,"GC receipt owner not qualified");
    /* One-shot exact private owner; owner consumes only one call even on
     * known refusal. Outer transaction owner must settle its rollback. */
    registered->entered=true;
    const char *params[]={a->key,a->task};const char *claim_params[]={a->key,a->lease};const char *task=a->task;
    char failed[32];snprintf(failed,sizeof(failed),"%lld",(long long)a->failed_retention_seconds);
    vr_db_result *rows=NULL,*r=NULL;bool staged=false,ok=false,savepoint=false;
    if(!command(tx,"SAVEPOINT gc_receipt_retire_draft",0,NULL,e)){
        registered->tainted=true;*out=VR_GC_RECEIPT_ROLLBACK_UNKNOWN;return false;
    }
    savepoint=true;
    if(!identity(tx,a,e)||!truth(tx,sole_sql,0,NULL,e)||!truth(tx,physical_sql,0,NULL,e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,e)||!command(tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,e)||
       !command(tx,"LOCK TABLE public.app_settings,public.assets,public.dubbing_jobs,public.operation_inbox,public.pipeline_runs,"
         "public.playout_asset_links,public.publish_batches,public.publish_jobs,public.render_executions,public.render_jobs,"
         "public.storage_object_refs,public.storage_objects,public.subtitle_jobs,public.subtitles,public.tasks IN SHARE ROW EXCLUSIVE MODE NOWAIT",0,NULL,e)||
       !truth(tx,sole_sql,0,NULL,e)||!identity(tx,a,e)||!alive(cancel))goto done;
    if(!vr_db_transaction_query(tx,"SELECT status::text FROM tasks WHERE id=$1::uuid FOR UPDATE",1,&task,&r,e)||vr_db_result_rows(r)!=1U)goto done;
    const char *status=vr_db_result_value(r,0,0,NULL);bool published=status&&!strcmp(status,"published");
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT storage_key FROM storage_objects WHERE storage_key=$1 AND state='deleting' AND lease_until=$2::timestamptz"
       " AND lease_until>clock_timestamp() AND retain_until<=clock_timestamp() AND (manual_hold_until IS NULL OR manual_hold_until<=clock_timestamp()) FOR UPDATE",2,claim_params,&r,e)||
       vr_db_result_rows(r)!=1U)goto done;
    vr_db_result_free(r);r=NULL;
    if(!truth(tx,blockers_sql,1,&task,e)||!truth(tx,full_sql,2,(const char *const[]){task,failed},e)||
       (published&&!truth(tx,batches_sql,1,&task,e))||
       !truth(tx,"SELECT NOT (EXISTS(SELECT 1 FROM assets WHERE storage_key=$1 AND task_id<>$2::uuid)"
       " OR EXISTS(SELECT 1 FROM subtitles WHERE storage_key=$1 AND task_id<>$2::uuid) OR EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$1)"
       " OR EXISTS(SELECT 1 FROM playout_asset_links p JOIN assets a ON a.id=p.asset_id WHERE a.storage_key=$1 AND (p.runtime_engine<>'rust-v2' OR p.status IN ('staging','ready'))))",2,params,e)||
       !alive(cancel)||!current_owner(a,db,tx))goto done;
    if(!vr_db_transaction_query(tx,receipt_rows_sql,2,params,&rows,e)||vr_db_result_rows(rows)>1000U)goto done;
    size_t count=vr_db_result_rows(rows);
    /* All attached receipts validate before updating any. Original
     * iterator can partially update but caller rollback restores them. */
    for(size_t i=0;i<count;++i){
        const char *valid=vr_db_result_value(rows,i,2,NULL);
        const char *metrics=vr_db_result_value(rows,i,3,NULL),*job=vr_db_result_value(rows,i,4,NULL),
            *flow=vr_db_result_value(rows,i,5,NULL),*mode=vr_db_result_value(rows,i,6,NULL),*finished=vr_db_result_value(rows,i,7,NULL);
        if(!valid||strcmp(valid,"t")||!metrics||!job||!flow||!mode||!finished||!alive(cancel))goto done;
    }
    for(size_t i=0;i<count;++i){
        const char *id=vr_db_result_value(rows,i,0,NULL),*asset=vr_db_result_value(rows,i,1,NULL);
        const char *metrics=vr_db_result_value(rows,i,3,NULL),*job=vr_db_result_value(rows,i,4,NULL),
            *flow=vr_db_result_value(rows,i,5,NULL),*mode=vr_db_result_value(rows,i,6,NULL),*finished=vr_db_result_value(rows,i,7,NULL);
        unsigned long changed=0;unsigned char parsed[16];
        if(!id||!asset||!vr_agent_uuid_parse(id,strlen(id),parsed)||!vr_agent_uuid_parse(asset,strlen(asset),parsed)||!alive(cancel)||!current_owner(a,db,tx)||
           !claim_current(tx,claim_params,e)||
           !vr_db_transaction_query(tx,"UPDATE render_executions SET uploaded_asset_id=NULL,metrics=COALESCE(metrics,'{}'::jsonb)||jsonb_build_object('resource_retired',true),"
             " updated_at=now() WHERE id=$1::uuid AND uploaded_asset_id=$2::uuid AND state='completed' AND jsonb_typeof(metrics)='object'",
              2,(const char *const[]){id,asset},&r,e)||!vr_db_result_affected_rows(r,&changed)||changed!=1U)goto done;
        vr_db_result_free(r);r=NULL;staged=true;
        if(!truth(tx,post_receipt_sql,9,(const char *const[]){id,asset,a->key,a->task,metrics,job,flow,mode,finished},e))goto done;
    }
    /* Repeat the complete readback after all updates and immediately
     * recheck the actual deleting lease using wall clock (not txn now). */
    for(size_t i=0;i<count;++i){
        const char *proof[]={vr_db_result_value(rows,i,0,NULL),vr_db_result_value(rows,i,1,NULL),a->key,a->task,
            vr_db_result_value(rows,i,3,NULL),vr_db_result_value(rows,i,4,NULL),vr_db_result_value(rows,i,5,NULL),
            vr_db_result_value(rows,i,6,NULL),vr_db_result_value(rows,i,7,NULL)};
        if(!alive(cancel)||!current_owner(a,db,tx)||!truth(tx,post_receipt_sql,9,proof,e))goto done;
    }
    if(!alive(cancel)||!current_owner(a,db,tx)||!identity(tx,a,e)||!truth(tx,sole_sql,0,NULL,e)||!claim_current(tx,claim_params,e)||!command(tx,"RELEASE SAVEPOINT gc_receipt_retire_draft",0,NULL,e))goto done;
    savepoint=false;*out=count?VR_GC_RECEIPT_STAGED_ROWS:VR_GC_RECEIPT_NO_ATTACHMENTS;ok=true;
done:
    vr_db_result_free(r);vr_db_result_free(rows);
    if(!ok&&savepoint){
        vr_error cleanup={0};
        if(!current_owner(a,db,tx)||!command(tx,"ROLLBACK TO SAVEPOINT gc_receipt_retire_draft",0,NULL,&cleanup)||
           !command(tx,"RELEASE SAVEPOINT gc_receipt_retire_draft",0,NULL,&cleanup)){
            registered->tainted=true;*out=VR_GC_RECEIPT_ROLLBACK_UNKNOWN;
        }
    }else if(!ok&&staged){registered->tainted=true;*out=VR_GC_RECEIPT_ROLLBACK_UNKNOWN;}
    return ok;
}
