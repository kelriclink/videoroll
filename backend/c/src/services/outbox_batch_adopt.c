#include "videoroll/outbox_batch_adopt.h"

#include <stdlib.h>
#include <string.h>

/* Batch branch of Rust outbox_dispatcher::adopt. Keep the cutover lock order
 * even though this branch does not change any publish jobs. A row lock alone
 * cannot prevent a concurrent insert of a duplicate event or inbox receipt. */
static const char lock_sql[] =
    "LOCK TABLE tasks,pipeline_runs,publish_batches,publish_jobs,operation_inbox,outbox_events"
    " IN SHARE ROW EXCLUSIVE MODE NOWAIT";

/* Match normalized text IDs rather than casting untrusted historical values.
 * Keep the original ID, operation key, payload and availability (including
 * delayed cleanup). Ambiguous records stay untouched for reconciliation. */
static const char adopt_sql[] =
    "UPDATE outbox_events e SET status='native_pending',updated_at=now(),"
    " task_name=CASE WHEN e.task_name='subtitle_service.cleanup_task'"
    " THEN 'rust.publish.cleanup' ELSE 'rust.publish.batch_finished' END"
    " FROM publish_batches b JOIN tasks t ON t.id=b.task_id"
    " WHERE e.aggregate_type='publish_batch' AND e.aggregate_id=b.id::text"
    " AND t.runtime_owner='rust'"
    " AND NOT EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.task_id=t.id AND w.engine<>'rust-v2'"
    "   AND w.state NOT IN ('succeeded','failed','canceled','completed','superseded'))"
    " AND e.status='pending' AND e.attempt_count=0 AND e.delivered_at IS NULL"
    " AND isfinite(e.available_at) AND isfinite(e.created_at) AND e.created_at<=now()"
    " AND e.heartbeat_at IS NULL AND e.last_error IS NULL"
    " AND e.lease_owner IS NULL AND e.lease_until IS NULL"
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox i WHERE i.operation_key=e.operation_key)"
    " AND NOT EXISTS(SELECT 1 FROM outbox_events o WHERE o.operation_key=e.operation_key AND o.id<>e.id)"
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb"
    " AND ((e.task_name='subtitle_service.cleanup_task' AND e.event_type='publish.cleanup'"
    "   AND b.state='succeeded' AND b.cleanup_enqueued_at IS NULL AND e.operation_key='publish-cleanup:'||b.id::text"
    "   AND e.args_json->'args'=jsonb_build_array(t.id::text,b.id::text))"
    " OR (e.task_name='subtitle_service.push_publish_workflow_event'"
    "   AND e.event_type='workflow.publish.finished'"
    "   AND b.state IN ('succeeded','failed','partial_failed')"
    "   AND e.operation_key='workflow-publish-finished:'||b.id::text||':'||b.state"
    "   AND e.args_json->'args'=jsonb_build_array(b.id::text,b.state,t.id::text)))";

bool vr_outbox_batch_adopt(vr_db_pool *pool, bool quiesced,
                           unsigned long *adopted, vr_error *error) {
    const char *native_only = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    vr_db_transaction *tx = NULL;
    vr_db_result *result = NULL;
    unsigned long count = 0;

    if (adopted) *adopted = 0;
    if (!pool || !adopted) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "missing batch adoption argument");
        return false;
    }
    const char *gate = getenv("VIDEOROLL_V2_C_OUTBOX_ADOPT");
    if (!gate || strcmp(gate, "true") || !quiesced || !native_only || strcmp(native_only, "true") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "batch adoption requires native-only mode and stopped producers/consumers");
        return false;
    }
    if (!vr_db_transaction_begin(pool, &tx, error)) return false;
    if (!vr_db_transaction_query(tx, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED",
                                 0, NULL, &result, error)) goto rollback;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(tx, "SET LOCAL row_security=off", 0, NULL, &result, error)) goto rollback;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(tx, lock_sql, 0, NULL, &result, error)) goto rollback;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(tx, adopt_sql, 0, NULL, &result, error)) goto rollback;
    if (!vr_db_result_affected_rows(result, &count)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "batch adoption count unavailable");
        goto rollback;
    }
    vr_db_result_free(result);
    if (!vr_db_transaction_commit(tx, error)) return false;
    *adopted = count;
    return true;

rollback:
    vr_db_result_free(result);
    vr_db_transaction_rollback(tx);
    return false;
}
