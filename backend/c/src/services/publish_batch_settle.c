#include "videoroll/publish_batch_settle.h"

#include <stdlib.h>
#include <string.h>

/* Writers of native receipts serialize on tasks, then lock the batch/jobs.
 * Narrow the first implementation to the original, unreplaced mixed batch:
 * no retries, older batches, or outcome fallback can justify cleanup. */
static const char task_sql[] =
    "SELECT id FROM tasks WHERE id=$1::uuid AND active_publish_batch_id=$2::uuid"
    " AND runtime_owner='rust' AND source_license::text<>'unknown'"
    " AND status::text='publishing' AND stopped_status IS NULL FOR UPDATE";
static const char batch_sql[] =
    "SELECT b.request_json->'auto_parent'='null'::jsonb FROM publish_batches b"
    " WHERE b.id=$2::uuid AND b.task_id=$1::uuid AND b.state='active' AND b.finished_at IS NULL"
    " AND b.cleanup_enqueued_at IS NULL AND b.cleanup_delivery_version=2"
    " AND b.request_json->>'runtime'='rust-mixed-v1'"
    " AND b.outcomes_json='{}'::jsonb"
    " AND b.request_json->>'fingerprint' ~ '^[0-9a-f]{64}$'"
    " AND NOT EXISTS(SELECT 1 FROM publish_batches other WHERE other.task_id=b.task_id AND other.id<>b.id)"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs other WHERE other.task_id=b.task_id AND other.batch_id IS DISTINCT FROM b.id)"
    " FOR UPDATE OF b";

/* Target shape and cardinality must agree exactly with admission. Receipts
 * cannot compensate for a missing, extra or wrong-account child. All SQL
 * casts below apply to known types, not untrusted request JSON strings. */
static const char aggregate_sql[] =
    "WITH targets AS (SELECT x, x->>'platform' platform FROM publish_batches b,"
    " LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(b.expected_targets)='array'"
    " THEN b.expected_targets ELSE '[]'::jsonb END) AS a(x) WHERE b.id=$2::uuid),"
    " jobs AS MATERIALIZED (SELECT j.* FROM publish_jobs j WHERE j.batch_id=$2::uuid ORDER BY j.id FOR UPDATE),"
    " classified AS (SELECT t.platform,t.x->>'key' target_key,CASE"
    " WHEN j.task_id IS DISTINCT FROM $1::uuid OR j.operation_key IS DISTINCT FROM 'publish-job:'||j.id::text"
    " OR j.finished_at IS NULL OR NOT isfinite(j.finished_at) OR j.finished_at>now()"
    " OR j.upload_active OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL"
    " OR i.completed_at IS NULL OR NOT isfinite(i.completed_at) OR i.completed_at>now()"
    " OR i.status IS DISTINCT FROM 'completed' OR i.lease_owner IS NOT NULL"
    " OR i.lease_until IS NOT NULL OR i.lease_token IS NOT NULL THEN NULL"
    " WHEN t.platform='bilibili' AND j.state::text='published' AND i.runtime_engine='python'"
    " AND j.bili_account_id IS NOT DISTINCT FROM j.account_id AND j.bvid ~ '^BV[[:alnum:]]{1,30}$'"
    " AND j.external_id=j.bvid AND j.response_json=i.result_json AND i.result_json->>'bvid'=j.bvid"
    " AND i.result_json @> '{\"native_bilibili\":true,\"confirmed\":true}'::jsonb THEN 'published'"
    " WHEN t.platform IN ('douyin','xiaohongshu','kuaishou') AND j.account_id IS NOT NULL"
    " AND i.runtime_engine='rust-sau-publish' AND i.request_json->>'job_id'=j.id::text"
    " AND i.result_json->>'job_id'=j.id::text AND i.attempt_count>0"
    " AND (SELECT count(*) FROM outbox_events e WHERE e.operation_key=j.operation_key)=1"
    " AND EXISTS(SELECT 1 FROM outbox_events e WHERE e.operation_key=j.operation_key"
    " AND e.aggregate_id=j.id::text AND e.aggregate_type='publish_job' AND e.event_type='publish.dispatch'"
    " AND e.task_name='social_publisher.process_job' AND e.args_json->'args'=jsonb_build_array(j.id::text)"
    " AND e.status='native_completed' AND e.delivered_at IS NOT NULL AND isfinite(e.delivered_at)"
    " AND e.delivered_at<=now() AND e.attempt_count=i.attempt_count AND e.lease_owner IS NULL AND e.lease_until IS NULL)"
    " AND j.response_json @> '{\"runtime\":\"rust\",\"driver\":\"sau\",\"receipt_verified\":false}'::jsonb"
    " THEN CASE"
    " WHEN j.state::text='failed' AND i.result_json->>'status'='failed' AND j.started_at IS NULL"
    " AND j.response_json->'started'='false'::jsonb AND NOT (j.response_json ? 'operator_receipt')"
    " AND NULLIF(j.external_id,'') IS NULL AND NULLIF(j.external_url,'') IS NULL"
    " AND NULLIF(j.bvid,'') IS NULL AND NULLIF(j.aid,'') IS NULL THEN 'failed'"
    " WHEN j.state::text='published' AND i.result_json->>'status' IN ('submitted','unknown')"
    " AND isfinite(j.started_at) AND j.started_at<=j.finished_at AND j.response_json->'started'='true'::jsonb"
    " AND NULLIF(btrim(j.external_id),'') IS NOT NULL AND NULLIF(j.response_json->>'operator_confirmed_at','') IS NOT NULL"
    " AND j.response_json->'operator_receipt' @> jsonb_build_object('source','operator_creator_center',"
    " 'platform',t.platform,'account_id',j.account_id,'external_id',j.external_id,'confirmed_in_creator_center',true)"
    " AND char_length(btrim(j.response_json#>>'{operator_receipt,evidence}')) BETWEEN 12 AND 2000 THEN 'published' END END child"
    " FROM targets t LEFT JOIN jobs j ON j.platform::text=t.platform"
    " AND t.x->'account_id'=COALESCE(to_jsonb(j.account_id),'null'::jsonb)"
    " AND t.x->>'key'=t.platform||':'||COALESCE(j.account_id::text,'default')"
    " LEFT JOIN operation_inbox i ON i.operation_key=j.operation_key)"
    " SELECT CASE WHEN count(child)=count(*) THEN CASE WHEN bool_and(child='published') THEN 'succeeded'"
    " WHEN bool_or(child='published') THEN 'partial_failed' ELSE 'failed' END END,"
    " jsonb_object_agg(COALESCE(target_key,''),jsonb_build_object('state',child))::text"
    " FROM classified HAVING count(*) BETWEEN 1 AND 4 AND count(*)=count(DISTINCT platform)"
    " AND count(*)=(SELECT count(*) FROM jobs)"
    " AND jsonb_agg(platform ORDER BY platform)=(SELECT jsonb_agg(p ORDER BY p) FROM publish_batches b,"
    " LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(b.request_json->'platforms')='array'"
    " THEN b.request_json->'platforms' ELSE '[]'::jsonb END) AS xs(p) WHERE b.id=$2::uuid)";

/* Automatic batches name their parent directly. A Bilibili child gets its
 * own later workflow generation; it is not a replacement for the parent.
 * Any other later generation (or an unrelated live flow) keeps this stale. */
static const char parent_sql[] =
    "SELECT w.id::text,j.id::text,j.state FROM publish_batches b JOIN vr2_workflows w ON w.task_id=b.task_id"
    " JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=w.task_id AND j.generation=w.generation"
    " WHERE b.id=$2::uuid AND b.task_id=$1::uuid AND w.current_stage='publish' AND j.stage='publish'"
    " AND w.state IN ('running','unknown') AND j.state IN ('awaiting','unknown')"
    " AND j.lease_token IS NULL AND j.lease_until IS NULL AND j.external_ticket='native-batch:'||b.id::text"
    " AND b.request_json->'auto_parent' @> jsonb_build_object('workflow_id',w.id,'job_id',j.id,'generation',w.generation)"
    " FOR UPDATE OF w,j";
static const char stale_sql[] =
    "SELECT EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.task_id=$1::uuid AND w.id IS DISTINCT FROM $3::uuid"
    " AND (w.state NOT IN ('succeeded','failed','canceled','completed','superseded')"
    " OR ($3::uuid IS NOT NULL AND w.generation >= (SELECT generation FROM pipeline_runs WHERE id=$3::uuid)))"
    " AND NOT (w.engine='rust-v2' AND w.state='succeeded' AND EXISTS(SELECT 1 FROM publish_jobs j"
    " WHERE j.batch_id=$2::uuid AND j.task_id=w.task_id AND j.platform::text='bilibili'"
    " AND j.id::text=w.request_json#>>'{bilibili_direct_v1,publish_job_id}')))"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state NOT IN ('published','failed'))"
    " OR EXISTS(SELECT 1 FROM outbox_events WHERE aggregate_id=$2::uuid::text AND aggregate_type='publish_batch'"
    " AND event_type IN ('workflow.publish.finished','publish.cleanup'))"
    " OR EXISTS(SELECT 1 FROM outbox_events WHERE operation_key='publish-cleanup:'||$2::uuid::text"
    " OR operation_key LIKE 'workflow-publish-finished:'||$2::uuid::text||':%')"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='publish-cleanup:'||$2::uuid::text"
    " OR operation_key LIKE 'workflow-publish-finished:'||$2::uuid::text||':%')";

static bool flag(vr_db_result *result) {
    const char *v = vr_db_result_value(result, 0, 0, NULL);
    return v && !strcmp(v, "t");
}

static bool write_rows(vr_db_transaction *tx, const char *sql, int n,
                       const char *const *args, unsigned long count, vr_error *error) {
    vr_db_result *r = NULL;
    unsigned long written = 0;
    bool ok = vr_db_transaction_query(tx, sql, n, args, &r, error);
    if (ok && (!vr_db_result_affected_rows(r, &written) || written != count)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "mixed publish settlement lost its write fence");
        ok = false;
    }
    vr_db_result_free(r);
    return ok;
}

static bool apply(vr_db_transaction *tx, const char *task, const char *batch,
                  const char *state, const char *outcomes, const char *flow,
                  const char *job, bool already_unknown, vr_error *error) {
    bool success = !strcmp(state, "succeeded"), failed = !strcmp(state, "failed");
    const char *code = success ? NULL : failed ? "PUBLISH_FAILED" : "PUBLISH_PARTIAL_FAILURE";
    const char *message = success ? NULL : failed ? "all publish targets failed" :
        "one or more publish targets failed; retry only failed targets";
    if (!write_rows(tx, "UPDATE publish_batches SET state=$2, outcomes_json=$3::jsonb,"
            " finished_at=now(),updated_at=now() WHERE id=$1::uuid AND state='active'",
            3, (const char *const[]){batch, state, outcomes}, 1, error) ||
        !write_rows(tx, "UPDATE tasks SET status=$2::task_status,error_code=$3,error_message=$4,updated_at=now()"
            " WHERE id=$1::uuid", 4, (const char *const[]){task, success ? "published" :
            failed ? "failed" : "publishing", code, message}, 1, error)) return false;
    if (flow && (success || !already_unknown)) {
        const char *next = success ? "succeeded" : "unknown";
        const char *why = success ? NULL : "native batch contains failed target receipts";
        if (!write_rows(tx, "UPDATE vr2_jobs SET state=$2, result=jsonb_build_object('batch_id',$3::uuid,"
                " 'confirmed',$4::boolean,'batch_state',$5::text),last_error=$6,finished_at=now(),updated_at=now() WHERE id=$1::uuid",
                6, (const char *const[]){job,next,batch,success ? "true" : "false",state,why}, 1, error) ||
            !write_rows(tx, "UPDATE vr2_workflows SET state=$2,last_error=$3,updated_at=now() WHERE id=$1::uuid",
                3, (const char *const[]){flow,next,why}, 1, error) ||
            !write_rows(tx, "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,jsonb_build_object('batch_id',$4::uuid,"
                " 'confirmed',$5::boolean,'batch_state',$6::text))", 6, (const char *const[]){flow,job,
                success ? "workflow.succeeded" : "job.unknown",batch,success ? "true" : "false",state}, 1, error)) return false;
    }
    if (!write_rows(tx, "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,"
            " args_json,operation_key,available_at,status) VALUES(gen_random_uuid(),'workflow.publish.finished',"
            " 'publish_batch',$2::uuid::text,'rust.publish.batch_finished',jsonb_build_object('args',"
            " jsonb_build_array($2::uuid,$3::text,$1::uuid)),'workflow-publish-finished:'||$2::uuid::text||':'||$3::text,"
            " now(),'native_pending')", 3, (const char *const[]){task,batch,state}, 1, error)) return false;
    return !success || write_rows(tx, "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,"
            " args_json,operation_key,available_at,status) VALUES(gen_random_uuid(),'publish.cleanup',"
            " 'publish_batch',$2::uuid::text,'rust.publish.cleanup',jsonb_build_object('args',"
            " jsonb_build_array($1::uuid,$2::uuid)),'publish-cleanup:'||$2::uuid::text,"
            " now()+interval '24 hours','native_pending')", 2, (const char *const[]){task,batch}, 1, error);
}

static bool enabled(const char *name) {
    const char *value = getenv(name);
    return value && !strcmp(value, "true");
}

bool vr_publish_batch_settle(vr_db_pool *pool, const char *task_id,
                             const char *batch_id, bool *changed, vr_error *error) {
    if (changed) *changed = false;
    if (!pool || !task_id || !batch_id || !changed) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "mixed publish settlement needs task and batch IDs");
        return false;
    }
    if (!enabled("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY") || !enabled("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")) {
        vr_error_set(error, VR_ERROR_CONFLICT, "mixed publish settlement requires native-only and mixed-publish mode");
        return false;
    }
    const char *args[] = {task_id, batch_id, NULL};
    vr_db_transaction *tx = NULL;
    vr_db_result *task = NULL, *batch = NULL, *parent = NULL, *stale = NULL, *aggregate = NULL;
    bool ok = false, applied = false;
    if (!vr_db_transaction_begin(pool, &tx, error)) goto done;
    bool bounded = vr_db_transaction_query(tx, "SELECT set_config('lock_timeout','250ms',true),"
        "set_config('statement_timeout','3s',true)", 0, NULL, &task, error);
    vr_db_result_free(task);
    task = NULL;
    if (!bounded || !vr_db_transaction_query(tx, task_sql, 2, args, &task, error)) goto done;
    if (!vr_db_result_rows(task)) goto commit;
    if (!vr_db_transaction_query(tx, batch_sql, 2, args, &batch, error)) goto done;
    if (!vr_db_result_rows(batch)) goto commit;
    const char *flow = NULL, *job = NULL;
    bool already_unknown = false;
    if (!flag(batch)) {
        if (!vr_db_transaction_query(tx, parent_sql, 2, args, &parent, error)) goto done;
        if (vr_db_result_rows(parent) != 1) goto commit;
        flow = vr_db_result_value(parent, 0, 0, NULL);
        job = vr_db_result_value(parent, 0, 1, NULL);
        already_unknown = !strcmp(vr_db_result_value(parent, 0, 2, NULL), "unknown");
    }
    args[2] = flow;
    if (!vr_db_transaction_query(tx, stale_sql, 3, args, &stale, error)) goto done;
    if (flag(stale)) goto commit;
    if (!vr_db_transaction_query(tx, aggregate_sql, 2, args, &aggregate, error)) goto done;
    const char *state = vr_db_result_value(aggregate, 0, 0, NULL);
    if (!state) goto commit;
    if (!apply(tx, task_id, batch_id, state, vr_db_result_value(aggregate, 0, 1, NULL),
               flow, job, already_unknown, error)) goto done;
    applied = true;
commit:
    ok = vr_db_transaction_commit(tx, error);
    tx = NULL;
    *changed = ok && applied;
done:
    vr_db_result_free(aggregate);
    vr_db_result_free(stale);
    vr_db_result_free(parent);
    vr_db_result_free(batch);
    vr_db_result_free(task);
    if (tx) vr_db_transaction_rollback(tx);
    return ok;
}
