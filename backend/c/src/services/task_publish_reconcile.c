#include "videoroll/task_publish_reconcile.h"
#include "videoroll/task_read.h"
#include "publish_batch_reconcile_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char candidate_sql[] =
    "SELECT t.id::text FROM tasks t"
    " WHERE t.id=ANY($1::uuid[]) AND t.runtime_owner='rust'"
    " AND t.status::text NOT IN ('published','canceled')"
    " AND t.stopped_status IS NULL AND t.active_publish_batch_id IS NULL"
    " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL"
    " AND EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=t.id"
    "   AND j.batch_id IS NULL AND j.state::text='published')"
    " AND NOT EXISTS(SELECT 1 FROM publish_batches b WHERE b.task_id=t.id)"
    " ORDER BY t.id FOR UPDATE OF t SKIP LOCKED";

/* Keep this predicate aligned with rust/src/task_ownership.rs::BLOCKERS. */
static const char blockers_sql_prefix[] =
    "SELECT array_remove(ARRAY["
    " CASE WHEN EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.task_id=t.id"
    "   AND w.id IS DISTINCT FROM $2::uuid"
    "   AND w.state NOT IN ('succeeded','failed','canceled','completed','superseded'))"
    "   THEN 'active_workflow' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM subtitle_jobs j WHERE j.task_id=t.id"
    "   AND (j.status::text NOT IN ('succeeded','failed','canceled','completed')"
    "     OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL))"
    "   THEN 'subtitle_job_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=t.id"
    "   AND (j.status::text NOT IN ('succeeded','failed','canceled','completed')"
    "     OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL))"
    "   THEN 'render_job_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM render_executions e"
    "   LEFT JOIN render_jobs j ON j.id=e.render_job_id"
    "   WHERE (e.task_id=t.id OR j.task_id=t.id)"
    "     AND e.state NOT IN ('completed','failed','canceled','lost')"
    "     AND NOT (e.runtime_engine='python' AND e.state='succeeded'"
    "       AND e.finished_at IS NOT NULL)) THEN 'render_execution_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM dubbing_jobs j WHERE j.task_id=t.id"
    "   AND (j.status NOT IN ('succeeded','failed','canceled','completed')"
    "     OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL))"
    "   THEN 'dubbing_job_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=t.id"
    "   AND (j.state::text IN ('draft','submitting','unknown')"
    "     OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL OR j.upload_active"
    "     OR (j.state::text IN ('submitted','published') AND"
    "       (CASE WHEN j.platform::text='bilibili'"
    "         THEN COALESCE(NULLIF(j.bvid,''),NULLIF(j.aid,''),NULLIF(j.external_id,''))"
    "         ELSE COALESCE(NULLIF(j.external_id,''),NULLIF(j.external_url,'')) END) IS NULL)"
    "     OR COALESCE(j.response_json->'auto_dub_p2'->>'state','')"
    "       NOT IN ('','published','failed'))) THEN 'publication_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM publish_batches b WHERE b.task_id=t.id"
    "   AND b.state NOT IN ('succeeded','failed','partial_failed'))"
    "   THEN 'publish_batch_unsettled' END,"
    " CASE WHEN EXISTS(SELECT 1 FROM operation_inbox i"
    "   WHERE i.id IS DISTINCT FROM $3::uuid"
    "     AND (i.task_id=t.id OR i.request_json->>'task_id'=t.id::text"
    "       OR i.operation_key='youtube-download:'||t.id::text"
    "       OR EXISTS(SELECT 1 FROM subtitle_jobs j WHERE j.task_id=t.id"
    "         AND j.operation_key=i.operation_key)"
    "       OR EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=t.id"
    "         AND j.operation_key=i.operation_key)"
    "       OR EXISTS(SELECT 1 FROM dubbing_jobs j WHERE j.task_id=t.id"
    "         AND j.operation_key=i.operation_key)"
    "       OR EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=t.id"
    "         AND j.operation_key=i.operation_key))"
    "     AND (i.status NOT IN ('completed','succeeded','failed','canceled')"
    "       OR i.lease_owner IS NOT NULL OR i.lease_until IS NOT NULL)"
    "     AND NOT (i.runtime_engine='python'"
    "       AND i.operation_key='youtube-download:'||t.id::text"
    "       AND i.request_json->>'task_id'=t.id::text AND i.status='pending'"
    "       AND i.attempt_count=0 AND i.lease_owner IS NULL"
    "       AND i.lease_until IS NULL AND i.result_json IS NULL))"
    "   THEN 'operation_unsettled' END,";

static const char blockers_sql_suffix[] =
    " CASE WHEN EXISTS(SELECT 1 FROM outbox_events e"
    "   LEFT JOIN operation_inbox i ON i.operation_key=e.operation_key"
    "   WHERE ((e.aggregate_type='task' AND e.aggregate_id=t.id::text)"
    "       OR (e.aggregate_type='pipeline_run' AND EXISTS(SELECT 1"
    "         FROM pipeline_runs w WHERE w.task_id=t.id AND w.id::text=e.aggregate_id))"
    "       OR (e.aggregate_type='publish_batch' AND EXISTS(SELECT 1"
    "         FROM publish_batches b WHERE b.task_id=t.id AND b.id::text=e.aggregate_id))"
    "       OR (e.aggregate_type='publish_job' AND EXISTS(SELECT 1"
    "         FROM publish_jobs j WHERE j.task_id=t.id AND j.id::text=e.aggregate_id))"
    "       OR (e.aggregate_type='render_job' AND EXISTS(SELECT 1"
    "         FROM render_jobs j WHERE j.task_id=t.id AND j.id::text=e.aggregate_id))"
    "       OR (e.aggregate_type='dubbing_job' AND EXISTS(SELECT 1"
    "         FROM dubbing_jobs j WHERE j.task_id=t.id AND j.id::text=e.aggregate_id))"
    "       OR (e.aggregate_type='subtitle_job' AND EXISTS(SELECT 1"
    "         FROM subtitle_jobs j WHERE j.task_id=t.id AND j.id::text=e.aggregate_id)))"
    "     AND NOT (e.status IN ('dispatched','native_completed')"
    "       AND COALESCE(i.status,'')='completed')"
    "     AND NOT ($4::uuid IS NOT NULL AND e.aggregate_type='publish_batch'"
    "       AND e.aggregate_id=$4::text AND e.status='native_pending'"
    "       AND e.attempt_count=0 AND e.lease_owner IS NULL"
    "       AND e.lease_until IS NULL AND e.delivered_at IS NULL AND i.id IS NULL"
    "       AND EXISTS(SELECT 1 FROM publish_batches b"
    "         WHERE b.id=$4 AND b.task_id=t.id"
    "           AND b.state IN ('succeeded','partial_failed','failed')"
    "           AND ((e.task_name='rust.publish.batch_finished'"
    "             AND e.event_type='workflow.publish.finished'"
    "             AND e.operation_key='workflow-publish-finished:'||b.id::text||':'||b.state"
    "             AND e.args_json=jsonb_build_object('args',jsonb_build_array(b.id,b.state,t.id)))"
    "           OR (b.state='succeeded' AND e.task_name='rust.publish.cleanup'"
    "             AND e.event_type='publish.cleanup'"
    "             AND e.operation_key='publish-cleanup:'||b.id::text"
    "             AND e.args_json=jsonb_build_object('args',jsonb_build_array(t.id,b.id)))))"
    "       AND NOT EXISTS(SELECT 1 FROM outbox_events dup"
    "         WHERE dup.operation_key=e.operation_key AND dup.id<>e.id))"
    "     AND NOT (e.status='pending' AND e.attempt_count=0"
    "       AND e.lease_owner IS NULL AND e.lease_until IS NULL"
    "       AND e.delivered_at IS NULL AND i.id IS NULL"
    "       AND e.aggregate_type='publish_batch'"
    "       AND e.task_name IN ('subtitle_service.cleanup_task',"
    "         'subtitle_service.push_publish_workflow_event')"
    "       AND NOT EXISTS(SELECT 1 FROM outbox_events dup"
    "         WHERE dup.operation_key=e.operation_key AND dup.id<>e.id)))"
    "   THEN 'outbox_unsettled' END,"
    " CASE WHEN t.status::text='publishing' THEN 'task_publishing' END"
    "],NULL)::text[] AS blockers FROM tasks t WHERE t.id=$1::uuid";

static const char confirmed_receipts_sql[] =
    "SELECT count(*) AS count,"
    " count(*) FILTER (WHERE batch_id IS NULL AND state::text='published'"
    "   AND lease_owner IS NULL AND lease_until IS NULL AND NOT upload_active"
    "   AND COALESCE(response_json->>'receipt_verified','true')<>'false'"
    "   AND COALESCE(response_json->>'confirmed','true')<>'false'"
    "   AND CASE WHEN platform::text='bilibili'"
    "     THEN COALESCE(NULLIF(trim(bvid),''),NULLIF(trim(aid),''),"
    "                    NULLIF(trim(external_id),'')) IS NOT NULL"
    "     ELSE COALESCE(NULLIF(trim(external_id),''),NULLIF(trim(external_url),'')) IS NOT NULL"
    "     END) AS confirmed,"
    " max(COALESCE(finished_at,updated_at)) AS receipt_at"
    " FROM publish_jobs WHERE task_id=$1::uuid";

static const char busy_sql[] =
    "SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND created_at>$2)"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM render_executions e"
    "   LEFT JOIN render_jobs j ON e.render_job_id=j.id"
    "   WHERE (e.task_id=$1::uuid OR j.task_id=$1::uuid)"
    "     AND (to_jsonb(e)->>'lease_owner' IS NOT NULL OR e.lease_until IS NOT NULL))"
    " OR EXISTS(SELECT 1 FROM operation_inbox i WHERE"
    "   (i.task_id=$1::uuid OR i.request_json->>'task_id'=$1::text"
    "     OR i.operation_key='youtube-download:'||$1::text"
    "     OR EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid"
    "       AND (i.operation_key=j.operation_key"
    "         OR i.operation_key='publish-job:'||j.id::text)))"
    "   AND (i.status NOT IN ('completed','succeeded','failed','canceled')"
    "     OR i.lease_owner IS NOT NULL OR i.lease_until IS NOT NULL"
    "     OR i.lease_token IS NOT NULL))"
    " OR EXISTS(SELECT 1 FROM outbox_events e"
    "   LEFT JOIN operation_inbox i ON i.operation_key=e.operation_key"
    "   WHERE (e.aggregate_type='task' AND e.aggregate_id=$1::text"
    "     OR EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid"
    "       AND (e.operation_key=j.operation_key"
    "         OR e.operation_key='publish-job:'||j.id::text"
    "         OR (e.aggregate_type='publish_job' AND e.aggregate_id=j.id::text))))"
    "   AND (e.lease_owner IS NOT NULL OR e.lease_until IS NOT NULL"
    "     OR e.status NOT IN ('dispatched','native_completed')"
    "     OR i.status IS DISTINCT FROM 'completed'))";

static const char update_task_sql[] =
    "UPDATE tasks SET status='published',error_code=NULL,error_message=NULL,updated_at=now()"
    " WHERE id=$1::uuid AND runtime_owner='rust'"
    " AND status::text NOT IN ('published','canceled')"
    " AND stopped_status IS NULL AND active_publish_batch_id IS NULL";

static bool uuid_text_valid(const char *value) {
    size_t index;
    if (value == NULL || strlen(value) != 36U) return false;
    for (index = 0U; index < 36U; ++index) {
        const char byte = value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') return false;
        } else if (!((byte >= '0' && byte <= '9') ||
                     (byte >= 'a' && byte <= 'f') ||
                     (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool format_uuid_array(const char *const ids[], size_t count,
                              char *output, size_t capacity) {
    size_t cursor = 0U;
    size_t index;
    if (output == NULL || capacity < 3U || count > VR_TASK_PUBLISH_RECONCILE_LIMIT ||
        (count > 0U && ids == NULL)) return false;
    output[cursor++] = '{';
    for (index = 0U; index < count; ++index) {
        if (!uuid_text_valid(ids[index]) || cursor + 38U > capacity) return false;
        if (index > 0U) output[cursor++] = ',';
        memcpy(output + cursor, ids[index], 36U);
        cursor += 36U;
    }
    output[cursor++] = '}';
    output[cursor] = '\0';
    return true;
}

static bool run_query(vr_db_transaction *transaction, const char *sql,
                      int parameter_count, const char *const parameters[],
                      vr_db_result **result, vr_error *error) {
    if (!vr_db_transaction_query(transaction, sql, parameter_count, parameters,
                                 result, error)) return false;
    if (vr_db_result_type(*result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(*result) != 1U || vr_db_result_columns(*result) == 0U) {
        vr_db_result_free(*result);
        *result = NULL;
        vr_error_set(error, VR_ERROR_INTERNAL, "publish reconciliation query returned an unexpected result");
        return false;
    }
    return true;
}

/* Original Rust storage::publication_cleanup_blocked, under the caller's task lock. */
static const char cleanup_blocked_sql[] =
    "SELECT"
    " EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
    "   AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid"
    "   AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    "   (state::text IN ('draft','submitting','unknown') OR"
    "    (state::text='submitted' AND response_json->>'runtime'='rust'"
    "     AND response_json->>'receipt_verified'='false'"
    "     AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2'"
    "   AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
    " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid AND"
    "   (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
    "    OR (status IN ('paused','preview_ready','needs_review') AND updated_at>now()-interval '7 days')))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid"
    "   AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
    "   AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
    "   AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p"
    "     WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
    "   AND state NOT IN ('submitted','published','failed'))";

bool vr_task_publication_cleanup_blocked(vr_db_transaction *transaction,
                                         const char *task_id, bool *blocked,
                                         vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    if (transaction == NULL || task_id == NULL || blocked == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publication cleanup guard");
        return false;
    }
    if (!run_query(transaction, cleanup_blocked_sql, 1,
                   (const char *const[]){task_id}, &result, error)) return false;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || (strcmp(value, "t") != 0 && strcmp(value, "f") != 0)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid publication cleanup guard result");
        return false;
    }
    *blocked = strcmp(value, "t") == 0;
    vr_db_result_free(result);
    return true;
}

bool vr_task_ownership_blockers_except_batch_waiter(vr_db_transaction *transaction,
    const char *task_id, const char *workflow, const char *job, const char *terminal,
    char *output, size_t output_capacity, vr_error *error) {
    char sql[8192];
    const char *parameters[4];
    vr_db_result *result = NULL;
    const char *value;
    size_t value_length;
    size_t cursor = 0U;
    int sql_length;
    if (transaction == NULL || task_id == NULL || output == NULL ||
        output_capacity == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid task blocker lookup");
        return false;
    }
    output[0] = '\0';
    sql_length = snprintf(sql, sizeof(sql), "%s%s",
                          blockers_sql_prefix, blockers_sql_suffix);
    if (sql_length < 0 || (size_t)sql_length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "task blocker query exceeds its limit");
        return false;
    }
    parameters[0] = task_id;
    parameters[1] = workflow;
    parameters[2] = job;
    parameters[3] = terminal;
    if (!run_query(transaction, sql, 4, parameters, &result, error)) return false;
    value = vr_db_result_value(result, 0U, 0U, &value_length);
    if (value == NULL || value_length < 2U || value[0] != '{' ||
        value[value_length - 1U] != '}') {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "task blocker query returned an invalid array");
        return false;
    }
    if (value_length == 2U) {
        vr_db_result_free(result);
        vr_error_clear(error);
        return true;
    }
    for (size_t index = 1U; index + 1U < value_length; ++index) {
        if (value[index] == ',') {
            if (cursor + 2U >= output_capacity) {
                vr_db_result_free(result);
                vr_error_set(error, VR_ERROR_INTERNAL,
                             "task blocker list exceeds its limit");
                return false;
            }
            output[cursor++] = ',';
            output[cursor++] = ' ';
        } else {
            if (cursor + 1U >= output_capacity) {
                vr_db_result_free(result);
                vr_error_set(error, VR_ERROR_INTERNAL,
                             "task blocker list exceeds its limit");
                return false;
            }
            output[cursor++] = value[index];
        }
    }
    output[cursor] = '\0';
    vr_db_result_free(result);
    vr_error_clear(error);
    return true;
}

bool vr_task_ownership_blockers(vr_db_transaction *transaction, const char *task_id,
                                char *output, size_t output_capacity, vr_error *error) {
    return vr_task_ownership_blockers_except_batch_waiter(transaction, task_id,
        NULL, NULL, NULL, output, output_capacity, error);
}

bool vr_task_publish_reconcile(vr_db_pool *database,
                               const char *const task_ids[], size_t task_count,
                               bool repaired[], size_t repaired_capacity,
                               vr_error *error) {
    char id_array[VR_TASK_PUBLISH_RECONCILE_LIMIT * 37U + 2U];
    const char *candidate_parameters[1];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    size_t candidate_count;
    size_t candidate_index;
    bool changed[VR_TASK_PUBLISH_RECONCILE_LIMIT] = {false};
    bool any_candidate;

    if (database == NULL || (task_count > 0U && task_ids == NULL) ||
        (task_count > 0U && repaired == NULL) ||
        task_count > VR_TASK_PUBLISH_RECONCILE_LIMIT || repaired_capacity < task_count) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish reconciliation input");
        return false;
    }
    if (repaired != NULL) {
        memset(repaired, 0, task_count * sizeof(*repaired));
    }
    if (task_count == 0U) {
        vr_error_clear(error);
        return true;
    }
    if (!format_uuid_array(task_ids, task_count, id_array, sizeof(id_array))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task identifier in publish reconciliation");
        return false;
    }
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    candidate_parameters[0] = id_array;
    if (!vr_db_transaction_query(transaction, candidate_sql, 1, candidate_parameters,
                                 &result, error)) {
        vr_db_transaction_rollback(transaction);
        return false;
    }
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_columns(result) != 1U ||
        vr_db_result_rows(result) > task_count) {
        vr_db_result_free(result);
        vr_db_transaction_rollback(transaction);
        vr_error_set(error, VR_ERROR_INTERNAL, "publish reconciliation candidate query returned an unexpected result");
        return false;
    }
    candidate_count = vr_db_result_rows(result);
    any_candidate = candidate_count > 0U;
    if (!any_candidate) {
        vr_db_result_free(result);
        vr_db_transaction_rollback(transaction);
        vr_error_clear(error);
        return true;
    }
    {
        char candidate_ids[VR_TASK_PUBLISH_RECONCILE_LIMIT][37];
        const char *lock_sql =
            "LOCK TABLE pipeline_runs,operation_inbox,subtitle_jobs,render_jobs,"
            "render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events "
            "IN SHARE ROW EXCLUSIVE MODE NOWAIT";
        const char *empty_parameters[1] = {NULL};

        memset(candidate_ids, 0, sizeof(candidate_ids));
        for (candidate_index = 0U; candidate_index < candidate_count; ++candidate_index) {
            size_t value_length = 0U;
            const char *value = vr_db_result_value(result, candidate_index, 0U, &value_length);
            if (value == NULL || value_length != 36U) {
                vr_db_result_free(result);
                vr_db_transaction_rollback(transaction);
                vr_error_set(error, VR_ERROR_INTERNAL, "publish reconciliation returned an invalid task ID");
                return false;
            }
            memcpy(candidate_ids[candidate_index], value, 36U);
            if (!uuid_text_valid(candidate_ids[candidate_index])) {
                vr_db_result_free(result);
                vr_db_transaction_rollback(transaction);
                vr_error_set(error, VR_ERROR_INTERNAL, "publish reconciliation returned an invalid task ID");
                return false;
            }
            candidate_ids[candidate_index][36] = '\0';
        }
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_query(transaction, lock_sql, 0, empty_parameters,
                                     &result, error)) {
            const bool lock_busy = error != NULL && error->code == VR_ERROR_LOCK_BUSY;
            vr_db_transaction_rollback(transaction);
            if (lock_busy) {
                vr_error_clear(error);
                return true;
            }
            return false;
        }
        vr_db_result_free(result);
        result = NULL;

        for (candidate_index = 0U; candidate_index < candidate_count; ++candidate_index) {
            char blockers[512];
            const char *receipt_parameters[1] = {candidate_ids[candidate_index]};
            char receipt_time[128];
            const char *busy_parameters[2];
            const char *busy;
            const char *update_parameters[1] = {candidate_ids[candidate_index]};
            unsigned long affected = 0UL;
            size_t input_index;

            receipt_time[0] = '\0';
            if (!vr_task_ownership_blockers(transaction,
                    candidate_ids[candidate_index], blockers,
                    sizeof(blockers), error)) {
                vr_db_transaction_rollback(transaction);
                return false;
            }
            if (blockers[0] != '\0' && strcmp(blockers, "task_publishing") != 0) {
                continue;
            }

            if (!run_query(transaction, confirmed_receipts_sql, 1, receipt_parameters,
                           &result, error)) {
                vr_db_transaction_rollback(transaction);
                return false;
            }
            {
                const char *count = vr_db_result_value(result, 0U, 0U, NULL);
                const char *confirmed = vr_db_result_value(result, 0U, 1U, NULL);
                const char *receipt = vr_db_result_value(result, 0U, 2U, NULL);
                if (count == NULL || confirmed == NULL || strcmp(count, "0") == 0 ||
                    strcmp(count, confirmed) != 0) {
                    vr_db_result_free(result);
                    result = NULL;
                    continue;
                }
                if (receipt != NULL) {
                    const size_t receipt_length = strlen(receipt);
                    if (receipt_length >= sizeof(receipt_time)) {
                        vr_db_result_free(result);
                        vr_db_transaction_rollback(transaction);
                        vr_error_set(error, VR_ERROR_INTERNAL, "publish receipt time exceeds its limit");
                        return false;
                    }
                    memcpy(receipt_time, receipt, receipt_length + 1U);
                }
            }
            vr_db_result_free(result);
            result = NULL;

            busy_parameters[0] = candidate_ids[candidate_index];
            busy_parameters[1] = receipt_time[0] == '\0' ? NULL : receipt_time;
            if (!run_query(transaction, busy_sql, 2, busy_parameters, &result, error)) {
                vr_db_transaction_rollback(transaction);
                return false;
            }
            busy = vr_db_result_value(result, 0U, 0U, NULL);
            if (busy == NULL || strcmp(busy, "t") == 0 || strcmp(busy, "true") == 0) {
                vr_db_result_free(result);
                result = NULL;
                continue;
            }
            vr_db_result_free(result);
            result = NULL;

            if (!vr_db_transaction_query(transaction, update_task_sql, 1,
                                         update_parameters, &result, error)) {
                vr_db_transaction_rollback(transaction);
                return false;
            }
            if (!vr_db_result_affected_rows(result, &affected)) {
                vr_db_result_free(result);
                vr_db_transaction_rollback(transaction);
                vr_error_set(error, VR_ERROR_INTERNAL, "publish reconciliation update count is invalid");
                return false;
            }
            vr_db_result_free(result);
            result = NULL;
            if (affected == 1UL) {
                for (input_index = 0U; input_index < task_count; ++input_index) {
                    if (strcasecmp(task_ids[input_index], candidate_ids[candidate_index]) == 0) {
                        changed[input_index] = true;
                        break;
                    }
                }
            }
        }
    }
    if (!vr_db_transaction_commit(transaction, error)) return false;
    memcpy(repaired, changed, task_count * sizeof(*repaired));
    vr_error_clear(error);
    return true;
}

/* This is only a shortlist. The existing transaction must revalidate ownership,
 * blockers and publication receipts under lock before writing anything. */
bool vr_task_reconcile_tick(vr_db_pool *database, char after[37], vr_error *error) {
    const char *ids[8];
    bool repaired[8];
    vr_db_result *rows = NULL;
    if (!vr_db_query_params(database,
        "SELECT t.id::text FROM tasks t WHERE ($1::uuid IS NULL OR t.id>$1)"
        " AND t.runtime_owner='rust' AND t.status NOT IN ('published','canceled')"
        " AND t.stopped_status IS NULL AND t.active_publish_batch_id IS NULL"
        " AND EXISTS(SELECT FROM publish_jobs p WHERE p.task_id=t.id"
        " AND p.batch_id IS NULL AND p.state='published')"
        " AND NOT EXISTS(SELECT FROM publish_batches b WHERE b.task_id=t.id)"
        " ORDER BY t.id LIMIT 8", 1, (const char *const[]){*after ? after : NULL}, &rows, error)) return false;
    size_t count = vr_db_result_rows(rows);
    for (size_t i = 0; i < count; i++) ids[i] = vr_db_result_value(rows, i, 0, NULL);
    bool ok = vr_task_publish_reconcile(database, ids, count, repaired, count, error);
    if (count == 8) memcpy(after, ids[count-1], 37);
    else *after = 0;
    vr_db_result_free(rows);
    return ok;
}
