#include "videoroll/outbox_delivery_guard.h"
#include "videoroll/outbox_batch_finished.h"

#include <stdlib.h>
#include <string.h>

#define DUE " e.id=$1::uuid AND e.task_name='rust.publish.batch_finished'" \
            " AND e.status='native_pending' AND e.available_at<=now()"

/* Discovery is only a hint. Lock task -> batch -> event -> inbox, then
 * recheck the relationships and delivery state before touching the ledger. */
static const char hint_sql[] =
    "SELECT b.task_id::text,b.id::text FROM outbox_events e JOIN publish_batches b"
    " ON b.id=CASE WHEN e.aggregate_id COLLATE \"C\""
    " ~ '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' THEN e.aggregate_id::uuid END"
    " WHERE" DUE;
static const char event_sql[] =
    "SELECT e.operation_key,CASE"
    " WHEN (e.aggregate_type='publish_batch' AND e.event_type='workflow.publish.finished'"
    " AND e.args_json->'args'->>1 IN ('succeeded','failed','partial_failed')"
    " AND e.args_json->'args'=jsonb_build_array($3::uuid,e.args_json->'args'->>1,$2::uuid)"
    " AND e.operation_key='workflow-publish-finished:'||$3::uuid::text||':'||(e.args_json->'args'->>1)"
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb) IS NOT TRUE"
    " THEN 'batch event envelope does not match original record'"
    " WHEN e.attempt_count<>0 OR e.delivered_at IS NOT NULL OR e.lease_owner IS NOT NULL"
    " OR e.lease_until IS NOT NULL OR e.heartbeat_at IS NOT NULL OR NOT isfinite(e.available_at)"
    " THEN 'existing operation requires reconciliation' END"
    " FROM outbox_events e WHERE" DUE " AND e.aggregate_id=$3::uuid::text FOR UPDATE OF e";

/* Only a freshly inserted receipt can emit a workflow notification. A
 * same-key insert by an independent writer does not grant us permission to
 * notify or ACK; rollback and classify the now-existing receipt on retry. */
static const char finish_sql[] =
    "WITH event AS (SELECT e.id,e.operation_key,b.task_id,b.id AS batch_id,b.state,"
    " b.state=e.args_json->'args'->>1 AS matches FROM outbox_events e"
    " JOIN publish_batches b ON b.id=$2::uuid WHERE" DUE "),"
    " resolved AS (SELECT event.*,CASE WHEN matches THEN ("
    " SELECT w.id FROM vr2_workflows w JOIN publish_jobs j"
    " ON j.id::text=COALESCE(w.configuration->'bilibili_direct_v1'->>'publish_job_id',"
    " w.configuration->>'bilibili_auto_job_id')"
    " WHERE w.task_id=event.task_id AND j.task_id=event.task_id AND j.batch_id=event.batch_id"
    " ORDER BY w.generation DESC LIMIT 1) END AS flow FROM event),"
    " receipt AS (INSERT INTO operation_inbox"
    " (id,operation_key,runtime_engine,status,request_json,result_json,completed_at)"
    " SELECT gen_random_uuid(),operation_key,'rust-publish-batch','completed',"
    " jsonb_build_object('outbox_event_id',id),"
    " CASE WHEN matches THEN jsonb_build_object('status','ok','task_id',task_id,'publish_batch_id',batch_id,"
    " 'publish_status',state,'workflow_id',flow)"
    " ELSE jsonb_build_object('status','superseded','publish_batch_id',batch_id) END,now() FROM resolved"
    " ON CONFLICT(operation_key) DO NOTHING RETURNING operation_key,result_json),"
    " notice AS (INSERT INTO workflow_events(id,workflow_id,kind,details)"
    " SELECT gen_random_uuid(),(result_json->>'workflow_id')::uuid,'publish.batch.finished',"
    " jsonb_build_object('task_id',result_json->'task_id','publish_batch_id',result_json->'publish_batch_id',"
    " 'status',result_json->'publish_status','operation_key',operation_key) FROM receipt"
    " WHERE result_json->>'workflow_id' IS NOT NULL RETURNING 1)"
    " SELECT EXISTS(SELECT 1 FROM receipt) AND"
    " EXISTS(SELECT 1 FROM resolved WHERE (flow IS NOT NULL)=(EXISTS(SELECT 1 FROM notice)))";

static bool cell_equals(vr_db_result *r, size_t column, const char *expected) {
    const char *value = vr_db_result_value(r, 0, column, NULL);
    return value && strcmp(value, expected) == 0;
}

static bool event_uuid(const char *id) {
    if (!id || strlen(id) != 36U) return false;
    for (size_t i = 0; i < 36U; ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (id[i] != '-') return false;
        } else if (!strchr("0123456789abcdefABCDEF", id[i])) {
            return false;
        }
    }
    return true;
}

static bool update_one(vr_db_transaction *tx, const char *sql,
                       const char *const params[], vr_error *error) {
    vr_db_result *result = NULL;
    unsigned long changed = 0;
    bool ok = vr_db_transaction_query(tx, sql, 2, params, &result, error);
    if (ok && (!vr_db_result_affected_rows(result, &changed) || changed != 1)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "batch notification lost its update fence");
        ok = false;
    }
    vr_db_result_free(result);
    return ok;
}

bool vr_outbox_batch_finished(vr_db_pool *pool, const char *event_id,
                              bool *acknowledged, vr_error *error) {
    if (acknowledged) *acknowledged = false;
    if (!pool || !event_uuid(event_id) || !acknowledged) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid batch notification argument");
        return false;
    }
    const char *mode = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    if (!mode || strcmp(mode, "true") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "batch notification requires native-only mode");
        return false;
    }

    vr_db_transaction *tx = NULL;
    vr_db_result *hint = NULL, *task = NULL, *batch = NULL, *event = NULL, *r = NULL;
    const char *params[] = {event_id, NULL, NULL};
    const char *key = NULL, *reason = NULL;
    bool duplicate = false, delivered = false, ok = false;
    vr_delivery_guard guard={0};
    ok=vr_delivery_begin(pool,event_id,"rust.publish.batch_finished",&guard,&tx,error);
    if (!tx) goto done;
    ok=false;
    if (!vr_db_transaction_query(tx, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED",
                                 0, NULL, &r, error)) goto done;
    vr_db_result_free(r);
    r = NULL;
    if (!vr_db_transaction_query(tx, "SELECT set_config('lock_timeout','250ms',true),"
            " set_config('statement_timeout','2s',true),set_config('row_security','off',true)", 0, NULL, &r, error)) goto done;
    vr_db_result_free(r);
    r = NULL;
    if (!vr_db_transaction_query(tx, hint_sql, 1, params, &hint, error)) goto done;
    if (!vr_db_result_rows(hint)) goto commit;
    params[1] = vr_db_result_value(hint, 0, 0, NULL);
    params[2] = vr_db_result_value(hint, 0, 1, NULL);

    if (!vr_db_transaction_query(tx, "SELECT runtime_owner FROM tasks WHERE id=$1::uuid FOR UPDATE",
                                 1, params + 1, &task, error)) goto done;
    if (!vr_db_result_rows(task)) goto commit;
    if (!vr_db_transaction_query(tx, "SELECT state FROM publish_batches WHERE task_id=$1::uuid"
            " AND id=$2::uuid FOR UPDATE", 2, params + 1, &batch, error)) goto done;
    if (!vr_db_result_rows(batch)) goto commit;
    if (!vr_db_transaction_query(tx, event_sql, 3, params, &event, error)) goto done;
    if (!vr_db_result_rows(event)) goto commit;
    key = vr_db_result_value(event, 0, 0, NULL);
    if (!key || strcmp(key,guard.key)) goto done;

    if (!vr_db_transaction_query(tx, "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
            " AND engine<>'rust-v2' AND state NOT IN ('succeeded','failed','canceled','completed','superseded'))",
            1, params + 1, &r, error)) goto done;
    if (cell_equals(r, 0, "t")) {
        reason = "historical workflow still active";
        goto defer;
    }
    vr_db_result_free(r);
    r = NULL;
    reason = vr_db_result_value(event, 0, 1, NULL);
    if (reason) goto defer;
    if (!cell_equals(batch, 0, "active") && !cell_equals(batch, 0, "succeeded") &&
        !cell_equals(batch, 0, "failed") && !cell_equals(batch, 0, "partial_failed")) {
        reason = "existing operation requires reconciliation";
        goto defer;
    }

    /* Rust checks an existing receipt before requiring ownership for new work.
     * Uncertain receipts (including stale lease evidence) remain untouched. */
    if (!vr_db_transaction_query(tx, "SELECT runtime_engine='rust-publish-batch' AND status='completed'"
            " AND isfinite(completed_at) AND completed_at<=clock_timestamp() AND lease_owner IS NULL"
            " AND lease_until IS NULL AND lease_token IS NULL"
            " FROM operation_inbox WHERE operation_key=$1 FOR UPDATE", 1, &key, &r, error)) goto done;
    duplicate = vr_db_result_rows(r) != 0;
    if (duplicate && !cell_equals(r, 0, "t")) {
        reason = "existing operation requires reconciliation";
        goto defer;
    }
    vr_db_result_free(r);
    r = NULL;
    if (!duplicate) {
        if (!cell_equals(task, 0, "rust")) {
            reason = "task is not Rust-owned";
            goto defer;
        }
        if (!vr_db_transaction_query(tx, finish_sql, 2,
                                     (const char *const[]){event_id, params[2]}, &r, error)) goto done;
        if (!cell_equals(r, 0, "t")) {
            vr_error_set(error, VR_ERROR_CONFLICT, "batch notification did not record a new receipt and its effects");
            goto done;
        }
    }
    if (!update_one(tx, "UPDATE outbox_events e SET status='native_completed',"
            " attempt_count=attempt_count+$2::integer,delivered_at=COALESCE(delivered_at,now()),"
            " updated_at=now(),lease_owner=NULL,lease_until=NULL,"
            " last_error=CASE WHEN $2::integer=0 THEN last_error END WHERE" DUE,
            (const char *const[]){event_id, duplicate ? "0" : "1"}, error)) goto done;
    delivered = true;
    goto commit;

defer:
    if (!update_one(tx, "UPDATE outbox_events e SET available_at=clock_timestamp()+interval '30 minutes',"
            " last_error=$2,updated_at=now() WHERE" DUE,
            (const char *const[]){event_id, reason}, error)) goto done;
commit:
    ok = vr_delivery_end(pool,tx,&guard,true,error);
    tx = NULL;
    *acknowledged = ok && delivered;
done:
    vr_db_result_free(r);
    vr_db_result_free(event);
    vr_db_result_free(batch);
    vr_db_result_free(task);
    vr_db_result_free(hint);
    if (tx) vr_delivery_end(pool,tx,&guard,false,error);
    vr_db_result_free(guard.intent);
    return ok;
}
