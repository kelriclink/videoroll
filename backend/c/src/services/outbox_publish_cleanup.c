#include "videoroll/outbox_delivery_guard.h"
#include "videoroll/outbox_publish_cleanup.h"
#include "videoroll/agent_verification.h"
#include "videoroll/storage.h"
#include "videoroll/terminal_native.h"
#include "outbox_publish_cleanup_policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Match Rust publish_batch_events::consume: lock task -> batch -> event ->
 * inbox before any object or workdir write. The event lookup is a hint,
 * not a claim; batch/task identity and due state are rechecked under locks. */
#define DUE " e.id=$1::uuid AND e.task_name='rust.publish.cleanup'" \
            " AND e.status='native_pending' AND e.available_at<=now()"

static const char task_sql[] =
    "SELECT t.id::text,t.runtime_owner,t.status::text FROM outbox_events e" VR_PUBLISH_CLEANUP_BATCH_JOIN
    " JOIN tasks t ON t.id=b.task_id WHERE" DUE " FOR UPDATE OF t";
static const char batch_sql[] =
    "SELECT b.id::text,b.state,b.cleanup_enqueued_at IS NOT NULL FROM outbox_events e" VR_PUBLISH_CLEANUP_BATCH_JOIN
    " WHERE" DUE " AND b.task_id=$2::uuid FOR UPDATE OF b";
static const char event_sql[] =
    "SELECT e.operation_key,CASE"
    " WHEN (e.event_type='publish.cleanup' AND e.aggregate_type='publish_batch'"
    " AND e.operation_key='publish-cleanup:'||$3::uuid::text"
    " AND e.args_json->'args'=jsonb_build_array($2::uuid,$3::uuid)"
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb) IS NOT TRUE"
    " THEN 'batch event envelope does not match original record'"
    " WHEN e.attempt_count<>0 OR e.delivered_at IS NOT NULL OR e.lease_owner IS NOT NULL"
    " OR e.lease_until IS NOT NULL OR e.heartbeat_at IS NOT NULL OR NOT isfinite(e.available_at)"
    " THEN 'existing operation requires reconciliation' END"
    " FROM outbox_events e WHERE" DUE " AND e.aggregate_id=$3::uuid::text FOR UPDATE OF e";

/* Preserve target-based currentness. A newer batch supersedes an older one
 * only for the same platform/account. Empty historical markers are ignored,
 * but all nonempty arrays must be valid before cleanup can be authorized. */
static const char targets_sql[] =
    "WITH batches AS MATERIALIZED (SELECT id,state,finished_at,created_at,expected_targets,"
    " CASE WHEN jsonb_typeof(expected_targets)='array' THEN jsonb_array_length(expected_targets) END n"
    " FROM publish_batches WHERE task_id=$1::uuid),"
    " targets AS MATERIALIZED (SELECT id,state,finished_at,created_at,"
    " (CASE WHEN jsonb_typeof(v->'platform')='string' THEN v->>'platform' END) COLLATE \"C\" platform,"
    " COALESCE(CASE WHEN jsonb_typeof(v->'account_id')='string' THEN NULLIF(v->>'account_id','') END,'default')"
    " COLLATE \"C\" account, CASE WHEN jsonb_typeof(v->'key')='string' THEN NULLIF(v->>'key','') END given_key"
    " FROM batches CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN n BETWEEN 1 AND 64"
    " THEN expected_targets ELSE '[]'::jsonb END) AS x(v)),"
    " latest AS (SELECT DISTINCT ON (platform,account) id,state,finished_at FROM targets"
    " ORDER BY platform,account,created_at DESC,id DESC),"
    " summary AS (SELECT COALESCE(bool_or(id=$2::uuid),false) is_current,"
    " COALESCE(bool_and(state='succeeded'),false) all_successful,"
    " bool_or(finished_at IS NULL OR NOT isfinite(finished_at)) incomplete,"
    " max(finished_at) FILTER (WHERE isfinite(finished_at))+interval '24 hours' due FROM latest)"
    " SELECT NOT EXISTS(SELECT 1 FROM batches WHERE n IS NULL OR n>64)"
    " AND NOT EXISTS(SELECT 1 FROM targets WHERE platform IS NULL OR platform NOT IN"
    " ('bilibili','douyin','xiaohongshu','kuaishou') OR given_key<>platform||':'||account)"
    " AND NOT EXISTS(SELECT 1 FROM targets GROUP BY id,platform,account HAVING count(*)>1),"
    " is_current,all_successful,incomplete,CASE WHEN due>now() THEN due::text END FROM summary";

/* Keep aligned with Rust storage::publication_cleanup_blocked. The parent
 * lock is already held; this check does not claim or mutate work items. */
static const char blocked_sql[] =
    "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
    " AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid"
    " AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text IN ('draft','submitting','unknown')"
    " OR (state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false'"
    " AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2'"
    " AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
    " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid"
    " AND (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
    " OR (status IN ('paused','preview_ready','needs_review') AND updated_at>now()-interval '7 days')))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid"
    " AND w.generation=(SELECT max(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
    " AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p"
    " WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
    " AND state NOT IN ('submitted','published','failed'))";

#define OWNED_REF "((r.owner_type='task' AND r.owner_id=$1::uuid) OR" \
    " (r.owner_type='workflow' AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=r.owner_id" \
    " AND w.task_id=$1::uuid AND w.state IN ('succeeded','failed','canceled'))))"
#define RELEASABLE(key) " EXISTS(SELECT 1 FROM assets a WHERE a.task_id=$1::uuid AND a.storage_key=" key ")" \
    " AND NOT EXISTS(SELECT 1 FROM assets a WHERE a.storage_key=" key " AND (a.task_id<>$1::uuid" \
    " OR a.kind::text IN ('video_final','video_dubbed','dubbing_audio','publish_result')))" \
    " AND NOT EXISTS(SELECT 1 FROM subtitles s WHERE s.task_id<>$1::uuid AND s.storage_key=" key ")" \
    " AND (EXISTS(SELECT 1 FROM assets a WHERE a.task_id=$1::uuid AND a.kind::text='video_final')" \
    " OR " key " IS DISTINCT FROM (SELECT a.storage_key FROM assets a WHERE a.task_id=$1::uuid" \
    " AND a.kind::text='video_raw' ORDER BY a.created_at DESC,a.id DESC LIMIT 1))"

#define OBJECT_LIMIT 1024U
/* Acquire object rows in a stable order before deleting refs. New refs take
 * a conflicting object lock via the canonical live-reference trigger. The
 * second statement rechecks business rows in a fresh READ COMMITTED snapshot. */
static const char candidates_sql[] =
    "SELECT o.storage_key FROM (SELECT DISTINCT r.storage_key FROM storage_object_refs r WHERE " OWNED_REF ") k"
    " JOIN storage_objects o USING(storage_key) WHERE o.state='live' AND (o.lease_until IS NULL OR o.lease_until<=now()) AND " RELEASABLE("o.storage_key")
    " ORDER BY o.storage_key COLLATE \"C\" LIMIT $2::integer FOR UPDATE OF o";

static const char release_sql[] =
    "WITH gone AS (DELETE FROM storage_object_refs r WHERE r.storage_key=$2 AND " OWNED_REF
    " AND " RELEASABLE("$2") " AND ($3::text IS NULL OR EXISTS(SELECT 1 FROM assets a"
    " JOIN storage_objects o ON o.storage_key=a.storage_key WHERE a.task_id=$1::uuid AND a.storage_key=$2"
    " AND a.kind::text=$3 AND o.state='live' AND a.sha256=o.checksum_sha256"
    " AND length(a.sha256)=64 AND left(a.sha256,16)=$4 AND a.size_bytes=o.size_bytes AND a.size_bytes>0)) RETURNING 1)"
    ", held AS (UPDATE storage_objects SET retain_until=GREATEST(retain_until,manual_hold_until,now()+interval '1 hour'),"
    " updated_at=now() WHERE storage_key=$2 AND state='live' AND EXISTS(SELECT 1 FROM gone) RETURNING 1)"
    " SELECT EXISTS(SELECT 1 FROM gone), EXISTS(SELECT 1 FROM held)";

static const char workdirs_sql[] =
    "WITH flow AS (SELECT id FROM vr2_workflows WHERE task_id=$1::uuid AND state='succeeded'"
    " ORDER BY generation DESC LIMIT 1)"
    ", saved AS (INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at)"
    " SELECT 'v2/'||kind||'/'||$1::uuid::text,$1::uuid,flow.id,now()+interval '1 hour' FROM flow"
    " CROSS JOIN (VALUES ('raw'),('sub'),('render'),('dubbing')) AS dirs(kind)"
    " ORDER BY 1 ON CONFLICT(path_key) DO UPDATE SET due_at=GREATEST(storage_workdirs.due_at,EXCLUDED.due_at),"
    " updated_at=now() WHERE storage_workdirs.state='retained' AND storage_workdirs.task_id=EXCLUDED.task_id"
    " AND (storage_workdirs.lease_until IS NULL OR storage_workdirs.lease_until<=now())"
    " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=storage_workdirs.workflow_id AND w.task_id=$1::uuid)"
    " RETURNING 1) SELECT count(*)=4*(SELECT count(*) FROM flow) FROM saved";

static bool cell(vr_db_result *r, size_t col, const char *expected) {
    const char *value=vr_db_result_value(r,0,col,NULL);
    return value && !strcmp(value,expected);
}

static bool command(vr_db_transaction *tx, const char *sql, int n, const char *const p[],
                    unsigned long min, unsigned long max, unsigned long *written, vr_error *error) {
    unsigned long count=0;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,error);
    if (ok && (!vr_db_result_affected_rows(r,&count) || count<min || count>max)) {
        vr_error_set(error,VR_ERROR_CONFLICT,"publication cleanup lost its write fence");
        ok=false;
    }
    vr_db_result_free(r);
    if (ok && written) *written=count;
    return ok;
}

static bool is_owner(const char *component, size_t n, const char *task) {
    unsigned char a[16], b[16];
    return vr_agent_uuid_parse(component,n,a) && vr_agent_uuid_parse(task,36,b) && !memcmp(a,b,sizeof(a));
}

/* Rust legacy generated names: match the registered asset kind and the exact
 * digest prefix, not just a directory prefix. Nothing here opens a file. */
static const char *original_name(const char *key, size_t cat, const char *name, char digest[17]) {
    const char *kind=NULL,*prefix=NULL,*suffix=NULL;
    const char *ext=strrchr(name,'.');
    if (!ext) return NULL;
    if (cat==4 && !memcmp(key,"work",4)) {kind="audio_wav";prefix="audio_";suffix=".wav";}
    else if (cat==3 && !memcmp(key,"raw",3)) {
        if (!strncmp(name,"video_",6)) {kind="video_raw";prefix="video_";suffix=ext;}
        else {kind="metadata_json";prefix="metadata_";suffix=".json";}
    } else if (cat==3 && !memcmp(key,"sub",3)) {
        if (!strcmp(ext,".srt")) {kind="subtitle_srt";prefix="subtitle_zh_";suffix=".srt";}
        else if (!strcmp(ext,".ass")) {kind="subtitle_ass";prefix="subtitle_zh_";suffix=".ass";}
        else {kind="segments_json";prefix=!strncmp(name,"subtitle_segments_",18)?"subtitle_segments_":"segments_";suffix=".json";}
    } else if (cat==5 && !memcmp(key,"final",5)) {kind="cover_image";prefix="cover_youtube_";suffix=".jpg";}
    if (!kind) return NULL;
    size_t start=strlen(prefix), n=strlen(name), end=strlen(suffix);
    if (n!=start+29+end || memcmp(name,prefix,start) || strcmp(name+n-end,suffix) || name[start+16]!='_')
        return NULL;
    for (size_t i=0;i<29;i++) if (i!=16 && !strchr("0123456789abcdefABCDEF",name[start+i])) return NULL;
    memcpy(digest,name+start,16);
    digest[16]='\0';
    return kind;
}

static bool classify_key(const char *task, const char *key, const char **kind, char digest[17]) {
    if (!key || !vr_storage_key_valid(key,strlen(key))) return false;
    if (!strncmp(key,"v2/",3)) {
        /* Unlike Rust task_asset_key, leave unknown v2 namespaces retained. */
        char owner[37];
        return vr_terminal_native_key_task(key,strlen(key),owner) && !strcmp(owner,task);
    }
    const char *slash=strchr(key,'/');
    if (!slash) return false;
    const char *owner=slash+1, *leaf=strchr(owner,'/');
    if (!leaf || strchr(leaf+1,'/') || !is_owner(owner,(size_t)(leaf-owner),task)) return false;
    *kind=original_name(key,(size_t)(slash-key),leaf+1,digest);
    return *kind!=NULL;
}

static bool release(vr_db_transaction *tx, const char *task, unsigned long *count, bool *over_limit, vr_error *e) {
    char cap[16];
    snprintf(cap,sizeof(cap),"%u",OBJECT_LIMIT+1U);
    vr_db_result *rows=NULL;
    if (!vr_db_transaction_query(tx,candidates_sql,2,(const char *const[]){task,cap},&rows,e)) return false;
    bool ok=true;
    size_t n=vr_db_result_rows(rows);
    *over_limit=n>OBJECT_LIMIT;
    for (size_t i=0;!(*over_limit) && i<n;i++) {
        const char *key=vr_db_result_value(rows,i,0,NULL), *kind=NULL;
        char digest[17];
        if (!classify_key(task,key,&kind,digest)) continue;
        vr_db_result *changed=NULL;
        ok=vr_db_transaction_query(tx,release_sql,4,(const char *const[]){task,key,kind,kind?digest:NULL},&changed,e);
        if (ok) {
            if (cell(changed,0,"t") && cell(changed,1,"t")) {
                /* Count distinct keys, not the number of deleted refs. */
                ++*count;
            } else if (!cell(changed,0,"f") || !cell(changed,1,"f")) {
                vr_error_set(e,VR_ERROR_CONFLICT,"publication cleanup lost its object retention fence");
                ok=false;
            }
        }
        vr_db_result_free(changed);
        if (!ok) break;
    }
    vr_db_result_free(rows);
    return ok;
}

static bool defer(vr_db_transaction *tx, const char *event, const char *reason,
                  const char *interval, const char *due, vr_error *e) {
    return command(tx,"UPDATE outbox_events e SET available_at=COALESCE($4::timestamptz,now()+$3::interval),"
                   " last_error=$2,updated_at=now() WHERE" DUE,
                   4,(const char *const[]){event,reason,interval,due},1,1,NULL,e);
}

static bool acknowledge(vr_db_transaction *tx, const char *event, const char *key,
                        const char *task, const char *batch, const char *status,
                        unsigned long count, vr_error *e) {
    if (status) {
        char n[32];
        snprintf(n,sizeof(n),"%lu",count);
        /* Do not swallow a concurrent same-key insert. Unique inbox conflict
         * rolls back all changes, including storage updates and batch marker. */
        if (!command(tx,"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,completed_at)"
                     " VALUES(gen_random_uuid(),$2,'rust-publish-batch','completed',jsonb_build_object('outbox_event_id',$1::uuid),"
                     " CASE WHEN $5::text='scheduled' THEN jsonb_build_object('status',$5,'task_id',$3::uuid,"
                     " 'publish_batch_id',$4::uuid,'released_refs',$6::bigint) ELSE jsonb_build_object('status',$5) END,now())",
                     6,(const char *const[]){event,key,task,batch,status,n},1,1,NULL,e)) return false;
    }
    return command(tx,"UPDATE outbox_events e SET status='native_completed',attempt_count=attempt_count+$2::integer,"
                   " delivered_at=COALESCE(delivered_at,now()),updated_at=now(),lease_owner=NULL,lease_until=NULL,"
                   " last_error=CASE WHEN $2::integer=0 THEN last_error END WHERE" DUE,
                   2,(const char *const[]){event,status?"1":"0"},1,1,NULL,e);
}

bool vr_outbox_publish_cleanup(vr_db_pool *db, const char *event, bool *acknowledged, vr_error *e) {
    if (acknowledged) *acknowledged=false;
    if (!db || !event || !acknowledged) {
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"missing publication cleanup argument");
        return false;
    }
    const char *mode=getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    const char *gate=getenv("VIDEOROLL_V2_C_PUBLISH_CLEANUP");
    if (!gate || strcmp(gate,"true") || !mode || strcmp(mode,"true")) {
        vr_error_set(e,VR_ERROR_CONFLICT,"publication cleanup requires native-only mode");
        return false;
    }
    vr_db_transaction *tx=NULL;
    vr_db_result *task=NULL,*batch=NULL,*outbox=NULL,*r=NULL,*targets=NULL;
    const char *p[]={event,NULL,NULL};
    const char *key=NULL,*status=NULL,*reason=NULL,*due=NULL,*delay="30 minutes";
    bool delivered=false,ok=false,over_limit=false;
    unsigned long count=0;
    vr_delivery_guard guard={0};
    ok=vr_delivery_begin(db,event,"rust.publish.cleanup",&guard,&tx,e);
    if (!tx) goto done;
    ok=false;
    if (!command(tx,"SET TRANSACTION ISOLATION LEVEL READ COMMITTED",0,NULL,0,0,NULL,e) ||
        !vr_db_transaction_query(tx,"SELECT set_config('lock_timeout','250ms',true),"
            "set_config('statement_timeout','2s',true),set_config('row_security','off',true)",0,NULL,&r,e)) goto done;
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,task_sql,1,p,&task,e)) goto done;
    if (!vr_db_result_rows(task)) goto commit;
    p[1]=vr_db_result_value(task,0,0,NULL);
    if (!vr_db_transaction_query(tx,batch_sql,2,p,&batch,e)) goto done;
    if (!vr_db_result_rows(batch)) goto commit;
    p[2]=vr_db_result_value(batch,0,0,NULL);
    if (!vr_db_transaction_query(tx,event_sql,3,p,&outbox,e)) goto done;
    if (!vr_db_result_rows(outbox)) goto commit;
    key=vr_db_result_value(outbox,0,0,NULL);
    if (!key || strcmp(key,guard.key)) goto done;

    if (!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
            " AND engine<>'rust-v2' AND state NOT IN ('succeeded','failed','canceled','completed','superseded'))",
            1,p+1,&r,e)) goto done;
    if (cell(r,0,"t")) {reason="historical workflow still active";goto postpone;}
    vr_db_result_free(r);r=NULL;
    reason=vr_db_result_value(outbox,0,1,NULL);
    if (reason) goto postpone;
    if (!vr_db_transaction_query(tx,"SELECT runtime_engine='rust-publish-batch' AND status='completed'"
            " AND isfinite(completed_at) AND completed_at<=now() AND lease_owner IS NULL"
            " AND lease_until IS NULL AND lease_token IS NULL"
            " AND EXISTS(SELECT 1 FROM outbox_events original WHERE original.operation_key=i.operation_key"
            " AND original.id::text=i.request_json->>'outbox_event_id' AND original.status='native_completed'"
            " AND original.task_name='rust.publish.cleanup' AND original.aggregate_id=$3::uuid::text"
            " AND original.args_json->'args'=jsonb_build_array($2::uuid,$3::uuid)"
            " AND original.attempt_count=1 AND original.delivered_at=i.completed_at)"
            " AND (i.result_json->>'status' IN ('superseded','canceled','already_scheduled') OR"
            " (i.result_json->>'status'='scheduled' AND i.result_json->'task_id'=to_jsonb($2::uuid)"
            " AND i.result_json->'publish_batch_id'=to_jsonb($3::uuid)"
            " AND jsonb_typeof(i.result_json->'released_refs')='number'"
            " AND (i.result_json->>'released_refs') ~ '^[0-9]+$'"
            " AND EXISTS(SELECT 1 FROM publish_batches WHERE id=$3::uuid AND cleanup_delivery_version=2"
            " AND cleanup_enqueued_at=i.completed_at)))"
            " FROM operation_inbox i WHERE operation_key=$1 FOR UPDATE",3,
            (const char *const[]){key,p[1],p[2]},&r,e)) goto done;
    if (vr_db_result_rows(r)) {
        if (cell(r,0,"t")) goto ack;
        reason="existing operation requires reconciliation";
        goto postpone;
    }
    vr_db_result_free(r);r=NULL;
    if (!cell(task,1,"rust")) {reason="task is not Rust-owned";goto postpone;}
    if (cell(batch,2,"t")) {status="already_scheduled";goto ack;}

    if (!vr_db_transaction_query(tx,targets_sql,2,p+1,&targets,e)) goto done;
    if (!cell(targets,0,"t")) {reason="invalid publication batch targets";goto postpone;}
    if (!cell(targets,1,"t")) {status="superseded";goto ack;}
    if (cell(task,2,"canceled")) {status="canceled";goto ack;}
    delay="10 minutes";
    if (!cell(task,2,"published") || !cell(batch,1,"succeeded") || !cell(targets,2,"t")) {
        reason="current publication batches not all successful";
        goto postpone;
    }
    /* If any target lacks a finite finish, retry instead of trusting others. */
    if (!cell(targets,3,"f") || (due=vr_db_result_value(targets,0,4,NULL))) {
        reason="waiting for 24h after latest target";
        goto postpone;
    }
    if (!vr_db_transaction_query(tx,blocked_sql,1,p+1,&r,e)) goto done;
    if (cell(r,0,"t")) {reason="media still held by active or unresolved work";goto postpone;}
    if (!release(tx,p[1],&count,&over_limit,e)) goto done;
    if (over_limit) {reason="publication cleanup candidate limit exceeded";goto postpone;}
    vr_db_result_free(r);r=NULL;
    if (!vr_db_transaction_query(tx,workdirs_sql,1,p+1,&r,e)) goto done;
    if (!cell(r,0,"t")) {
        vr_error_set(e,VR_ERROR_CONFLICT,"publication cleanup lost workdir ownership");
        goto done;
    }
    if (!command(tx,"UPDATE publish_batches SET cleanup_enqueued_at=now(),cleanup_delivery_version=2,updated_at=now()"
                    " WHERE id=$1::uuid AND cleanup_enqueued_at IS NULL",1,p+2,1,1,NULL,e)) goto done;
    status="scheduled";
ack:
    if (!acknowledge(tx,event,key,p[1],p[2],status,count,e)) goto done;
    delivered=true;
    goto commit;
postpone:
    if (!defer(tx,event,reason,delay,due,e)) goto done;
commit:
    ok=vr_delivery_end(db,tx,&guard,true,e);
    tx=NULL;
    *acknowledged=ok && delivered;
done:
    vr_db_result_free(r);
    vr_db_result_free(targets);
    vr_db_result_free(outbox);
    vr_db_result_free(batch);
    vr_db_result_free(task);
    if (tx) vr_delivery_end(db,tx,&guard,false,e);
    vr_db_result_free(guard.intent);
    return ok;
}
