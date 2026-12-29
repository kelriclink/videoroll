#include "videoroll/publish_timeout.h"
#include "videoroll/task_publish_reconcile.h"
#include "publish_batch_reconcile_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PAGE_SIZE = 100, MAX_HOURS = 3650 * 24 };
static const char scan_gate[] = "videoroll:v2:publish-timeout-scan";
static const char lock_ledgers_sql[] =
    "LOCK TABLE publish_jobs,publish_batches,operation_inbox,outbox_events"
    " IN SHARE ROW EXCLUSIVE MODE NOWAIT";

static const char fence_sql[] =
    "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    " (state::text IN ('draft','submitting','submitted','published','unknown')"
    " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
    " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))"
    ;
static const char select_task_sql[] =
    "SELECT status::text,error_code FROM tasks t"
    " WHERE id=$1::uuid AND runtime_owner='rust' AND status::text IN ('publishing','published','failed') AND updated_at<$2::timestamptz"
    " AND isfinite(updated_at)"
    " AND stopped_status IS NULL AND to_jsonb(t)->>'lock_owner' IS NULL"
    " AND to_jsonb(t)->>'lock_until' IS NULL"
    " FOR UPDATE SKIP LOCKED"
    ;
static const char standalone_busy_sql[] =
    "SELECT"
    " EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown'))"
    " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND"
    " (state IN ('pending','running','awaiting','unknown') OR"
    " (stage='publish' AND state='succeeded' AND COALESCE(result->>'skipped','')='')))"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM operation_inbox i WHERE"
    " (i.task_id=$1::uuid OR i.request_json->>'task_id'=$1::uuid::text OR"
    " EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid AND"
    " (i.operation_key=j.operation_key OR i.operation_key='publish-job:'||j.id::text)))"
    " AND (i.status NOT IN ('completed','succeeded','failed','canceled')"
    " OR i.lease_owner IS NOT NULL OR i.lease_until IS NOT NULL))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    " (updated_at >= $2::timestamptz OR heartbeat_at >= $2::timestamptz OR lease_until>now()"
    " OR state::text NOT IN ('draft','submitting','unknown','failed')"
    " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
    " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL"
    " OR COALESCE(response_json->'auto_dub_p2'->>'state','') NOT IN ('','published','failed')))"
    " OR EXISTS(SELECT 1 FROM operation_inbox i WHERE"
    " (i.task_id=$1::uuid OR i.request_json->>'task_id'=$1::uuid::text)"
    " AND (i.operation_key LIKE 'publish%' OR i.operation_key LIKE '%:publish:%')"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid))"
    " OR EXISTS(SELECT 1 FROM outbox_events e WHERE e.aggregate_type='task' AND e.aggregate_id=$1::uuid::text"
    " AND (e.event_type LIKE 'publish%' OR e.task_name LIKE '%publish%')"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid))"
    ;
static const char uncertain_sql[] =
    "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid"
    " AND state::text IN ('draft','submitting','unknown'))"
    ;
static const char quarantine_sql[] =
    "UPDATE publish_jobs SET state='unknown',upload_active=false,"
    " lease_owner=NULL,lease_until=NULL,finished_at=COALESCE(finished_at,now()),updated_at=now(),"
    " response_json=COALESCE(response_json,'{}'::jsonb)||jsonb_build_object("
    " 'timeout_recovery','unknown','verify_platform_before_retry',true)"
    " WHERE task_id=$1::uuid AND state::text IN ('draft','submitting')"
    ;
static const char scan_sql[] =
    "SELECT t.updated_at::text,t.id::text FROM tasks t WHERE t.runtime_owner='rust'"
    " AND (t.status::text='publishing' OR (t.status::text IN ('published','failed') AND EXISTS("
    " SELECT 1 FROM publish_batches b JOIN operation_inbox i"
    " ON i.task_id=t.id AND i.external_ticket='native-batch:'||b.id::text"
    " AND i.runtime_engine='rust-v2' AND i.stage='publish' AND i.status='awaiting'"
    " WHERE b.id=t.active_publish_batch_id AND b.task_id=t.id AND b.state IN ('succeeded','failed','partial_failed')"
    " AND b.request_json->>'runtime'='rust-mixed-v1' AND b.request_json->'auto_parent'->>'job_id'=i.id::text)))"
    " AND t.updated_at<$1 AND isfinite(t.updated_at)"
    " AND ($2::timestamptz IS NULL OR (t.updated_at,t.id)>($2,$3::uuid))"
    " ORDER BY t.updated_at,t.id LIMIT 100"
    ;

typedef enum { DEFERRED, RECOVERED, TASK_ERROR } recovery;

static bool internal(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_INTERNAL, "%s", message);
    return false;
}

static int64_t clamp_hours(int64_t hours) {
    return hours < 1 ? 1 : hours > MAX_HOURS ? MAX_HOURS : hours;
}

int64_t vr_publish_timeout_hours(void) {
    const char *value = getenv("PUBLISHING_TASK_TIMEOUT_HOURS");
    if (!value || !*value) return 48;
    const char *p = value + (*value == '+' || *value == '-');
    if (!*p) return 48;
    for (; *p; ++p) if (*p < '0' || *p > '9') return 48;
    errno = 0;
    intmax_t parsed = strtoimax(value, NULL, 10);
    if (errno == ERANGE || parsed < INT64_MIN || parsed > INT64_MAX) return 48;
    return clamp_hours((int64_t)parsed);
}

static bool column_eq(vr_db_result *r, size_t row, size_t col, const char *expected) {
    const char *value = vr_db_result_value(r, row, col, NULL);
    return value && strcmp(value, expected) == 0;
}

static bool bool_cell(vr_db_result *r, bool *value, vr_error *error) {
    if (vr_db_result_rows(r) != 1U ||
        (!column_eq(r, 0, 0, "t") && !column_eq(r, 0, 0, "f")))
        return internal(error, "unexpected publish-timeout scalar result");
    *value = column_eq(r, 0, 0, "t");
    return true;
}

static bool tx_bool(vr_db_transaction *tx, const char *sql, int n,
                    const char *const params[], bool *value, vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = vr_db_transaction_query(tx, sql, n, params, &result, error) &&
              bool_cell(result, value, error);
    vr_db_result_free(result);
    return ok;
}

static bool tx_exec(vr_db_transaction *tx, const char *sql, int n,
                    const char *const params[], vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = vr_db_transaction_query(tx, sql, n, params, &result, error);
    vr_db_result_free(result);
    return ok;
}

bool vr_publish_timeout_publication_fence(vr_db_transaction *tx, const char *task_id,
                                          bool *blocked, vr_error *error) {
    if (!tx || !task_id || !blocked) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publication fence lookup");
        return false;
    }
    return tx_bool(tx, fence_sql, 1, &task_id, blocked, error);
}

static bool allowed_blockers(const char *reasons, bool batch) {
    while (*reasons) {
        size_t n = strcspn(reasons, ",");
#define MATCH(s) (n == sizeof(s) - 1U && memcmp(reasons, s, n) == 0)
        if (!MATCH("task_publishing") && !MATCH("publication_unsettled") &&
            !(batch && MATCH("publish_batch_unsettled"))) return false;
#undef MATCH
        reasons += n;
        if (*reasons) {
            if (reasons[1] != ' ') return false;
            reasons += 2;
        }
    }
    return true;
}

static recovery recover_standalone(vr_db_transaction *tx, const char *task,
                                    const char *cutoff, int64_t hours, vr_error *error) {
    char blockers[2048];
    const char *params[] = {task, cutoff};
    bool busy, uncertain;
    if (!vr_task_ownership_blockers(tx, task, blockers, sizeof(blockers), error))
        return TASK_ERROR;
    if (!allowed_blockers(blockers, false)) return DEFERRED;
    if (!tx_bool(tx, standalone_busy_sql, 2, params, &busy, error)) return TASK_ERROR;
    if (busy) return DEFERRED;
    if (!tx_bool(tx, uncertain_sql, 1, &task, &uncertain, error)) return TASK_ERROR;
    if (uncertain && !tx_exec(tx, quarantine_sql, 1, &task, error)) return TASK_ERROR;

    const char *code = uncertain ? "PUBLISH_OUTCOME_UNKNOWN" : "PUBLISHING_TIMEOUT";
    char timeout[80];
    (void)snprintf(timeout, sizeof(timeout), "publishing status exceeded %" PRId64 " hours", hours);
    const char *message = uncertain ?
        "Publishing timed out; external outcome unconfirmed. Verify the platform before retry." : timeout;
    return tx_exec(tx, "UPDATE tasks SET status='failed',error_code=$2::text,"
                       "error_message=$3::text,updated_at=now() WHERE id=$1::uuid",
                   3, (const char *const[]){task, code, message}, error) ? RECOVERED : TASK_ERROR;
}

static const char verify_waiter_sql[] =
    "SELECT EXISTS("
    " SELECT 1 FROM pipeline_runs w JOIN operation_inbox i ON i.workflow_id=w.id"
    " WHERE w.id=$1::uuid AND w.task_id=$3::uuid AND w.generation=$4::integer AND w.engine='rust-v2'"
    " AND w.state='running' AND w.current_stage='publish' AND w.updated_at<$6::timestamptz"
    " AND i.id=$2::uuid AND i.task_id=$3::uuid AND i.generation=$4::integer AND i.runtime_engine='rust-v2'"
    " AND i.stage='publish' AND i.status='awaiting' AND i.external_ticket=$5::text"
    " AND i.operation_key=$7::text AND i.updated_at<$6::timestamptz AND i.lease_owner IS NULL"
    " AND i.lease_token IS NULL AND i.lease_until IS NULL AND i.finished_at IS NULL"
    " AND i.completed_at IS NULL AND i.result_json IS NULL"
    " AND NOT EXISTS(SELECT 1 FROM pipeline_runs newer WHERE newer.task_id=$3::uuid AND newer.engine='rust-v2' AND newer.generation>$4::integer)"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs p WHERE p.operation_key=i.operation_key)"
    " AND NOT EXISTS(SELECT 1 FROM outbox_events e WHERE e.operation_key=i.operation_key)"
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox other WHERE other.workflow_id=w.id"
    " AND other.id<>i.id AND (other.status NOT IN ('completed','succeeded','failed','canceled')"
    " OR other.lease_owner IS NOT NULL OR other.lease_until IS NOT NULL OR other.lease_token IS NOT NULL))"
    " )"
    ;
static const char batch_busy_sql[] =
    "SELECT"
    " EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND active_publish_batch_id IS DISTINCT FROM $2::uuid)"
    " OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND id IS DISTINCT FROM $3::uuid AND state IN ('running','paused','unknown'))"
    " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND id IS DISTINCT FROM $4::uuid AND state IN ('pending','running','awaiting','unknown'))"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid)"
    " OR EXISTS(SELECT 1 FROM operation_inbox i WHERE"
    " (i.task_id=$1::uuid OR i.request_json->>'task_id'=$1::uuid::text OR"
    " EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid AND"
    " (i.operation_key=j.operation_key OR i.operation_key='publish-job:'||j.id::text)))"
    " AND i.id IS DISTINCT FROM $4::uuid"
    " AND (i.status NOT IN ('completed','succeeded','failed','canceled') OR"
    " i.lease_owner IS NOT NULL OR i.lease_until IS NOT NULL OR i.lease_token IS NOT NULL))"
    " OR EXISTS(SELECT 1 FROM outbox_events e LEFT JOIN operation_inbox i ON i.operation_key=e.operation_key"
    " WHERE e.aggregate_type='publish_batch' AND e.aggregate_id=$2::uuid::text"
    " AND NOT COALESCE(($5::text IS NOT NULL AND e.lease_owner IS NULL AND e.lease_until IS NULL"
    " AND ((e.status='native_pending' AND e.attempt_count=0 AND e.delivered_at IS NULL AND i.id IS NULL)"
    " OR (e.status='native_completed' AND i.runtime_engine='rust-publish-batch' AND i.status='completed'"
    " AND i.lease_owner IS NULL AND i.lease_until IS NULL AND i.lease_token IS NULL))"
    " AND ((e.task_name='rust.publish.batch_finished' AND e.event_type='workflow.publish.finished'"
    " AND e.operation_key='workflow-publish-finished:'||$2::uuid::text||':'||$5::text"
    " AND e.args_json=jsonb_build_object('args',jsonb_build_array($2::uuid,$5::text,$1::uuid)))"
    " OR ($5::text='succeeded' AND e.task_name='rust.publish.cleanup' AND e.event_type='publish.cleanup'"
    " AND e.operation_key='publish-cleanup:'||$2::uuid::text"
    " AND e.args_json=jsonb_build_object('args',jsonb_build_array($1::uuid,$2::uuid))))"
    " AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=e.operation_key AND dup.id<>e.id)),false))"
    ;
static const char batch_jobs_sql[] =
    "SELECT j.id,j.task_id,j.batch_id,j.platform::text||':'||COALESCE(j.account_id::text,'default'),j.state::text,"
    " COALESCE((j.response_json->'runtime'='\"rust\"'::jsonb AND j.response_json->'receipt_verified'='false'::jsonb),false),"
    " (j.finished_at IS NOT NULL AND isfinite(j.finished_at) AND j.finished_at <= $5::timestamptz) IS TRUE,"
    " (j.operation_key='publish-job:'||j.id::text AND (j.response_json IS NULL OR jsonb_typeof(j.response_json)='object')) IS TRUE,"
    " (j.updated_at >= $2::timestamptz OR j.heartbeat_at >= $2::timestamptz OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL OR j.upload_active"
    " OR COALESCE(j.response_json->'auto_dub_p2'->>'state','') NOT IN ('','published','failed')) IS TRUE AS busy,"
    " (NULLIF(j.external_id,'') IS NOT NULL OR NULLIF(j.external_url,'') IS NOT NULL"
    " OR NULLIF(j.bvid,'') IS NOT NULL OR NULLIF(j.aid,'') IS NOT NULL) AS any_receipt,"
    " CASE WHEN j.platform::text='bilibili' THEN COALESCE(NULLIF(j.bvid,''),NULLIF(j.aid,''),NULLIF(j.external_id,'')) IS NOT NULL"
    " ELSE COALESCE(NULLIF(j.external_id,''),NULLIF(j.external_url,'')) IS NOT NULL END AS valid_receipt,"
    " (EXISTS(SELECT 1 FROM operation_inbox i WHERE i.operation_key=j.operation_key OR i.operation_key='publish-job:'||j.id::text)"
    " OR EXISTS(SELECT 1 FROM outbox_events e WHERE e.operation_key=j.operation_key OR"
    " e.operation_key='publish-job:'||j.id::text OR (e.aggregate_type='publish_job' AND e.aggregate_id=j.id::text))"
    " OR EXISTS(SELECT 1 FROM operation_inbox i WHERE"
    " (i.task_id=$1::uuid OR i.request_json->>'task_id'=$1::uuid::text)"
    " AND i.id IS DISTINCT FROM $4::uuid"
    " AND (i.operation_key LIKE 'publish%' OR i.operation_key LIKE '%:publish:%')"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs p WHERE p.task_id=$1::uuid AND"
    " (p.operation_key=i.operation_key OR 'publish-job:'||p.id::text=i.operation_key))"
    " )"
    " OR EXISTS(SELECT 1 FROM outbox_events e WHERE e.aggregate_type='task' AND e.aggregate_id=$1::uuid::text"
    " AND (e.event_type LIKE 'publish%' OR e.task_name LIKE '%publish%'))) AS has_delivery"
    " FROM publish_jobs j WHERE j.task_id=$1::uuid OR j.batch_id=$3::uuid ORDER BY j.id LIMIT 65"
    ;
static const char batch_quarantine_sql[] =
    "UPDATE publish_jobs SET state='unknown',upload_active=false,"
    " finished_at=COALESCE(finished_at,now()),updated_at=now(),"
    " response_json=COALESCE(response_json,'{}'::jsonb)||jsonb_build_object("
    " 'timeout_recovery','unknown','verify_platform_before_retry',true)"
    " WHERE id=$1::uuid AND task_id=$2::uuid AND batch_id=$3::uuid AND state::text IN ('draft','submitting')"
    ;

/* Read only enough rows to disprove a single complete batch snapshot. */
static const char select_batch_sql[] =
    "SELECT id,state,expected_targets,outcomes_json,request_json,"
    " (isfinite(updated_at) AND updated_at<$2::timestamptz) IS TRUE,"
    " finished_at IS NULL,cleanup_enqueued_at IS NULL,"
    " (finished_at IS NOT NULL AND isfinite(finished_at) AND finished_at<$2::timestamptz) IS TRUE,"
    " finished_at::text FROM publish_batches WHERE task_id=$1::uuid ORDER BY id LIMIT 2";

static yyjson_doc *doc_cell(vr_db_result *r, size_t col) {
    size_t len = 0;
    const char *value = vr_db_result_value(r, 0, col, &len);
    return value ? yyjson_read(value, len, 0) : NULL;
}

static bool json_string_eq(yyjson_val *value, const char *expected) {
    size_t length = strlen(expected);
    return yyjson_is_str(value) && yyjson_get_len(value) == length &&
           memcmp(yyjson_get_str(value), expected, length) == 0;
}

static recovery verified_waiter(vr_db_transaction *tx, const char *task, const char *batch,
                                const char *cutoff, yyjson_val *parent,
                                char flow[37], char job[37], vr_error *error) {
    if (!vr_publish_batch_uuid_text(yyjson_obj_get(parent, "workflow_id"), flow) ||
        !vr_publish_batch_uuid_text(yyjson_obj_get(parent, "job_id"), job)) return DEFERRED;
    yyjson_val *number = yyjson_obj_get(parent, "generation");
    uint64_t generation = 0;
    if (yyjson_is_uint(number)) generation = yyjson_get_uint(number);
    else if (yyjson_is_sint(number) && yyjson_get_sint(number) > 0)
        generation = (uint64_t)yyjson_get_sint(number);
    if (!generation || generation > INT32_MAX) return DEFERRED;

    /* Parent admission already takes the Task lock; fence independent legacy writers. */
    if (!tx_exec(tx, "LOCK TABLE pipeline_runs IN SHARE ROW EXCLUSIVE MODE NOWAIT",
                 0, NULL, error)) return error->code == VR_ERROR_LOCK_BUSY ? DEFERRED : TASK_ERROR;
    char gen[16], ticket[64], operation[80];
    (void)snprintf(gen, sizeof(gen), "%" PRIu64, generation);
    (void)snprintf(ticket, sizeof(ticket), "native-batch:%s", batch);
    (void)snprintf(operation, sizeof(operation), "vr2:%s:publish:%s", flow, gen);
    bool valid;
    if (!tx_bool(tx, verify_waiter_sql, 7,
                 (const char *const[]){flow, job, task, gen, ticket, cutoff, operation},
                 &valid, error)) return TASK_ERROR;
    return valid ? RECOVERED : DEFERRED;
}

static recovery recover_batch(vr_db_transaction *tx, const char *task, const char *cutoff,
                              const char *task_status, const char *task_error, vr_error *error) {
    vr_db_result *row = NULL, *jobs = NULL;
    yyjson_doc *request_doc = NULL, *expected_doc = NULL, *outcomes_doc = NULL;
    target_list targets = {0};
    recovery result = DEFERRED;
    const char *terminal = NULL;
    char blockers[2048], flow[37], waiter[37];
    const char *parent_flow = NULL, *parent_job = NULL;
    const char *orphans[MAX_TARGETS];
    bool seen[MAX_TARGETS] = {0};
    size_t orphan_count = 0, successes = 0;
    if (!vr_db_transaction_query(tx, select_batch_sql, 2,
            (const char *const[]){task, cutoff}, &row, error)) goto failed;
    if (vr_db_result_rows(row) != 1U || !column_eq(row, 0, 5, "t")) goto done;
    const char *batch = vr_db_result_value(row, 0, 0, NULL);
    const char *state = vr_db_result_value(row, 0, 1, NULL);
    if (!batch || !state || !task_status) goto done;
    if (strcmp(state, "active") == 0 && strcmp(task_status, "publishing") == 0 &&
        column_eq(row, 0, 6, "t") && column_eq(row, 0, 7, "t")) {
        /* Active: both terminal clocks must still be absent. */
    } else if ((strcmp(state, "succeeded") == 0 && strcmp(task_status, "published") == 0 && !task_error) ||
               (strcmp(state, "partial_failed") == 0 && strcmp(task_status, "publishing") == 0 &&
                task_error && strcmp(task_error, "PUBLISH_PARTIAL_FAILURE") == 0 && column_eq(row, 0, 7, "t")) ||
               (strcmp(state, "failed") == 0 && strcmp(task_status, "failed") == 0 &&
                task_error && strcmp(task_error, "PUBLISH_FAILED") == 0 && column_eq(row, 0, 7, "t"))) {
        if (!column_eq(row, 0, 8, "t")) goto done;
        terminal = state;
    } else goto done;
    request_doc = doc_cell(row, 4);
    if (!request_doc) goto invalid_json;
    yyjson_val *request = yyjson_doc_get_root(request_doc);
    if (!json_string_eq(yyjson_obj_get(request, "runtime"), "rust-mixed-v1")) goto done;
    yyjson_val *parent = yyjson_obj_get(request, "auto_parent");
    if (parent && !yyjson_is_null(parent)) {
        recovery check = verified_waiter(tx, task, batch, cutoff, parent, flow, waiter, error);
        if (check == TASK_ERROR) goto failed;
        if (check == DEFERRED) goto done;
        parent_flow = flow; parent_job = waiter;
    } else if (terminal) goto done;

    if (!vr_task_ownership_blockers_except_batch_waiter(tx, task, parent_flow, parent_job,
            terminal ? batch : NULL, blockers, sizeof(blockers), error)) goto failed;
    if (!allowed_blockers(blockers, true)) goto done;
    expected_doc = doc_cell(row, 2); outcomes_doc = doc_cell(row, 3);
    if (!expected_doc || !outcomes_doc) goto invalid_json;
    yyjson_val *outcomes = yyjson_doc_get_root(outcomes_doc);
    if (!yyjson_is_obj(outcomes) || yyjson_obj_size(outcomes) != 0U) goto done;
    if (!vr_publish_batch_target_keys(yyjson_doc_get_root(expected_doc), &targets, error)) goto failed;
    bool busy;
    if (!tx_bool(tx, batch_busy_sql, 5,
            (const char *const[]){task, batch, parent_flow, parent_job, terminal}, &busy, error)) goto failed;
    if (busy) goto done;
    if (!vr_db_transaction_query(tx, batch_jobs_sql, 5,
            (const char *const[]){task, cutoff, batch, parent_job, vr_db_result_value(row, 0, 9, NULL)},
            &jobs, error)) goto failed;
    if (vr_db_result_rows(jobs) != targets.count) goto done;
    for (size_t i = 0; i < targets.count; ++i) {
        if (!column_eq(jobs, i, 1, task) || !column_eq(jobs, i, 2, batch) ||
            column_eq(jobs, i, 8, "t") || (terminal && !column_eq(jobs, i, 6, "t"))) goto done;
        size_t target = 0;
        while (target < targets.count && !column_eq(jobs, i, 3, targets.key[target])) ++target;
        if (target == targets.count || seen[target]) goto done;
        seen[target] = true;

        bool submitted = column_eq(jobs, i, 4, "submitted");
        bool any_receipt = column_eq(jobs, i, 9, "t");
        if ((submitted || column_eq(jobs, i, 4, "published")) && column_eq(jobs, i, 10, "t"))
            ++successes;
        else if ((submitted && !any_receipt && column_eq(jobs, i, 5, "t")) ||
                 (column_eq(jobs, i, 4, "failed") && !any_receipt) || column_eq(jobs, i, 4, "unknown"))
            continue;
        else if (!terminal && !any_receipt && !column_eq(jobs, i, 11, "t") &&
                 column_eq(jobs, i, 7, "t") &&
                 (column_eq(jobs, i, 4, "draft") || column_eq(jobs, i, 4, "submitting")))
            orphans[orphan_count++] = vr_db_result_value(jobs, i, 0, NULL);
        else goto done;
    }
    if (terminal) {
        const char *computed = successes == targets.count ? "succeeded" : successes ? "partial_failed" : "failed";
        /* Never re-aggregate or touch task/batch timestamps or cleanup state here. */
        if (strcmp(terminal, computed) != 0) goto done;
        if (!vr_publish_batch_settle_parent(tx, task, batch, request, terminal, error)) goto failed;
    } else {
        for (size_t i = 0; i < orphan_count; ++i)
            if (!tx_exec(tx, batch_quarantine_sql, 3, (const char *const[]){orphans[i], task, batch}, error)) goto failed;
        if (!vr_publish_batch_reconcile_native(tx, task, batch, error)) goto failed;
    }
    result = RECOVERED;
done:
    vr_publish_batch_free_targets(&targets);
    yyjson_doc_free(request_doc); yyjson_doc_free(expected_doc); yyjson_doc_free(outcomes_doc);
    vr_db_result_free(row); vr_db_result_free(jobs);
    return result;
invalid_json:
    internal(error, "invalid publish-timeout batch JSON");
failed:
    result = TASK_ERROR;
    goto done;
}

static recovery recover_one(vr_db_pool *pool, const char *task, const char *cutoff,
                            int64_t hours, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    recovery result = DEFERRED;
    bool has_batch;
    if (!vr_db_transaction_begin(pool, &tx, error)) return TASK_ERROR;
    if (!vr_db_transaction_query(tx, select_task_sql, 2,
                                 (const char *const[]){task, cutoff}, &row, error)) goto failed;
    if (!vr_db_result_rows(row)) goto done;
    if (!tx_exec(tx, lock_ledgers_sql, 0, NULL, error)) goto failed;
    if (!tx_bool(tx, "SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)",
                 1, &task, &has_batch, error)) goto failed;
    if (has_batch)
        result = recover_batch(tx, task, cutoff, vr_db_result_value(row, 0, 0, NULL),
                               vr_db_result_value(row, 0, 1, NULL), error);
    else if (column_eq(row, 0, 0, "publishing"))
        result = recover_standalone(tx, task, cutoff, hours, error);
done:
    vr_db_result_free(row);
    if (result == RECOVERED)
        return vr_db_transaction_commit(tx, error) ? RECOVERED : TASK_ERROR;
    if (!vr_db_transaction_rollback_checked(tx)) {
        internal(error, "publish-timeout task rollback failed");
        return TASK_ERROR;
    }
    return result;
failed:
    result = error->code == VR_ERROR_LOCK_BUSY ? DEFERRED : TASK_ERROR;
    goto done;
}

static bool pool_exec(vr_db_pool *pool, const char *sql, vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = vr_db_query_params(pool, sql, 0, NULL, &result, error);
    vr_db_result_free(result);
    return ok;
}

static bool copy_cell(vr_db_result *r, size_t row, size_t col, char *out, size_t cap) {
    size_t n;
    const char *value = vr_db_result_value(r, row, col, &n);
    if (!value || !n || n >= cap) return false;
    memcpy(out, value, n + 1U);
    return true;
}

bool vr_publish_timeout_tick(vr_db_pool *pool, const char *database_url, int64_t hours,
                             vr_publish_timeout_cursor *cursor,
                             vr_publish_timeout_stats *stats,
                             const volatile sig_atomic_t *stop, vr_error *error) {
    vr_error local_error = {0};
    if (!error) error = &local_error;
    vr_error_clear(error);
    if (stats) *stats = (vr_publish_timeout_stats){0};
    if (!pool || !database_url || !cursor || !stats ||
        !memchr(cursor->updated_at, 0, sizeof(cursor->updated_at)) ||
        !memchr(cursor->task_id, 0, sizeof(cursor->task_id)) ||
        (!!cursor->updated_at[0] != !!cursor->task_id[0])) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish-timeout scan arguments");
        return false;
    }
    if (stop && *stop) return true;
    vr_db_pool *gate = NULL;
    vr_db_result *reply = NULL;
    vr_publish_timeout_cursor page[PAGE_SIZE];
    const char *tag = scan_gate;
    char cutoff[64], hour_param[24];
    bool held, ok = false;
    hours = clamp_hours(hours);
    (void)snprintf(hour_param, sizeof(hour_param), "%" PRId64, hours);
    const char *h = hour_param;

    /* This single-connection pool is never shared or reopened. A disconnect
     * discards the slot and the next ping aborts; closing always drops the lock. */
    if (!vr_db_pool_open(database_url, 1U, 5U, &gate, error) ||
        !pool_exec(gate, "SET statement_timeout=5000", error) ||
        !pool_exec(gate, "SET idle_session_timeout=0", error) ||
        !pool_exec(gate, "SET DateStyle TO ISO, YMD", error) ||
        !pool_exec(gate, "SET TimeZone TO UTC", error)) goto done;
    if (!vr_db_query_params(gate, "SELECT pg_try_advisory_lock(hashtextextended($1::text,0))",
                            1, &tag, &reply, error) || !bool_cell(reply, &held, error)) goto done;
    vr_db_result_free(reply); reply = NULL;
    if (!held) { stats->gate_busy = true; ok = true; goto done; }

    if (!vr_db_query_params(gate, "SELECT (clock_timestamp()-$1::integer*interval '1 hour')::text",
                            1, &h, &reply, error)) goto done;
    if (!copy_cell(reply, 0, 0, cutoff, sizeof(cutoff))) {
        internal(error, "unexpected publish-timeout cutoff");
        goto done;
    }
    vr_db_result_free(reply); reply = NULL;
    if (!vr_db_query_params(gate, scan_sql, 3, (const char *const[]){cutoff,
                            cursor->updated_at[0] ? cursor->updated_at : NULL,
                            cursor->task_id[0] ? cursor->task_id : NULL}, &reply, error)) goto done;
    const size_t count = vr_db_result_rows(reply);
    if (count > PAGE_SIZE) { internal(error, "unexpected publish-timeout page size"); goto done; }
    for (size_t i = 0; i < count; ++i) {
        page[i] = (vr_publish_timeout_cursor){0};
        if (!copy_cell(reply, i, 0, page[i].updated_at, sizeof(page[i].updated_at)) ||
            !copy_cell(reply, i, 1, page[i].task_id, sizeof(page[i].task_id))) {
            internal(error, "unexpected publish-timeout page row"); goto done;
        }
    }
    vr_db_result_free(reply); reply = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (stop && *stop) { ok = true; goto done; }
        if (!pool_exec(gate, "SELECT 1", error)) goto done;
        if (stop && *stop) { ok = true; goto done; }
        vr_error task_error = {0};
        recovery result = recover_one(pool, page[i].task_id, cutoff, hours, &task_error);
        ++stats->scanned;
        if (result == RECOVERED) ++stats->recovered;
        else {
            ++stats->deferred;
            if (result == TASK_ERROR) ++stats->errors;
        }
        *cursor = page[i];
    }
    if (count < PAGE_SIZE) *cursor = (vr_publish_timeout_cursor){0};
    vr_error_clear(error);
    ok = true;
done:
    vr_db_result_free(reply);
    vr_db_pool_close(gate);
    return ok;
}
