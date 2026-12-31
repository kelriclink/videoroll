#define _POSIX_C_SOURCE 200809L
#include "videoroll/render_recovery.h"

#include "render_receipt.h"
#include "videoroll/storage.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NATIVE_AWAITING \
    " FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id" \
    " JOIN pipeline_runs w ON w.id=e.workflow_id JOIN tasks t ON t.id=e.task_id" \
    " WHERE e.runtime_engine='rust-v2' AND j.runtime_engine='rust-v2'" \
    " AND ((j.stage='render' AND e.mode<>'dub_burn_in')" \
    "   OR (j.stage='dubbing' AND e.mode='dub_burn_in'))" \
    " AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id" \
    " AND j.status='awaiting' AND j.external_ticket=e.id::text" \
    " AND w.engine='rust-v2' AND w.task_id=e.task_id AND w.state='running'" \
    " AND t.runtime_owner='rust'"

#define PARENT_READY \
    " AND w.current_stage=j.stage" \
    " AND t.status::text NOT IN ('canceled','failed','publishing','published')"

#define EXECUTION_EXPIRED \
    " AND (e.state='queued' OR (e.state IN ('running','uploading') AND e.lease_until<=now()))"

#define UPLOAD_READY NATIVE_AWAITING PARENT_READY EXECUTION_EXPIRED \
    " AND e.uploaded_asset_id IS NOT NULL"
#define TERMINAL_READY NATIVE_AWAITING \
    " AND t.status::text<>'canceled' AND e.state IN ('completed','failed')"

enum { RECOVERY_BATCH_MAX = 100, UUID_TEXT_SIZE = 37, RECEIPT_COLUMNS = 10 };

static bool execute(vr_db_pool *database, const char *sql, const char *execution_id,
                    vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[] = {execution_id};
    bool okay = vr_db_query_params(database, sql, execution_id != NULL ? 1 : 0,
                                   execution_id != NULL ? parameters : NULL,
                                   &result, error);
    vr_db_result_free(result);
    return okay;
}

static bool stopped(vr_render_recovery_stop stopping) {
    return stopping != NULL && stopping();
}

/* A changed/missing parent is benign; a failed query is not. */
static int lock_row(vr_db_transaction *transaction, const char *sql,
                    int count, const char *const parameters[]) {
    vr_db_result *result = NULL;
    vr_error error;
    int locked = vr_db_transaction_query(transaction, sql, count, parameters,
                                         &result, &error) ? (vr_db_result_rows(result) == 1U) : -1;
    vr_db_result_free(result);
    return locked;
}

static bool recover_upload(vr_db_pool *database, const char *root,
                           const vr_render_receipt *receipt, vr_render_recovery_stop stopping) {
    static const char task_sql[] =
        "SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND status::text NOT IN ('canceled','failed','publishing','published') FOR UPDATE";
    static const char flow_sql[] =
        "SELECT id FROM pipeline_runs WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND engine='rust-v2' AND state='running' AND current_stage=$3 FOR UPDATE";
    static const char job_sql[] =
        "SELECT id FROM operation_inbox WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND workflow_id=$3::uuid AND external_ticket=$4 AND stage=$5"
        " AND runtime_engine='rust-v2' AND status='awaiting' FOR UPDATE";
    static const char complete_sql[] =
        "UPDATE render_executions e SET state='completed',progress=100,"
        " output_json=jsonb_build_object('remote_execution_id',e.id,'asset_id',e.uploaded_asset_id,"
        " 'storage_key',$7::text,'mode',e.mode,'remote_completed',true),"
        " lease_until=NULL,error_message=NULL,finished_at=now(),updated_at=now()"
        " WHERE e.id=$1::uuid AND e.task_id=$2::uuid AND e.workflow_id=$3::uuid"
        " AND e.job_id=$4::uuid AND e.runtime_engine='rust-v2'"
        " AND e.mode=$5 AND e.uploaded_asset_id=$6::uuid" EXECUTION_EXPIRED
        " AND EXISTS(SELECT 1 FROM assets a JOIN storage_objects o ON o.storage_key=a.storage_key"
        " JOIN storage_object_refs r ON r.storage_key=a.storage_key"
        " WHERE a.id=$6::uuid AND a.task_id=$2::uuid AND a.kind::text=$10"
        " AND a.storage_key=$7 AND a.sha256=$8 AND a.size_bytes=$9::bigint"
        " AND o.state='live' AND o.checksum_sha256=$8 AND o.size_bytes=$9::bigint"
        " AND r.owner_type='workflow' AND r.owner_id=$3::uuid AND r.role=$10)";
    static const char current_sql[] =
        "SELECT (state IN ('queued','running','uploading'))::text FROM render_executions"
        " WHERE id=$1::uuid";
    const bool p2 = strcmp(receipt->mode, "dub_burn_in") == 0;
    const char *stage = p2 ? "dubbing" : "render";
    const char *kind = p2 ? "video_dubbed" : "video_final";
    vr_render_asset asset;
    char file_sha[65];
    uint64_t file_size;
    char size_text[32];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    unsigned long changed = 0UL;
    vr_error error;
    bool okay = false;

    // Verify the committed upload before taking the parent locks.
    if (strcmp(receipt->mode, "noop") == 0 ||
        !vr_render_read_output_asset(database, receipt, true, &asset)) return false;
    int fd = vr_storage_open_file(root, asset.key, &file_size, &error);
    if (fd < 0) return false;
    (void)close(fd);
    if (file_size != asset.size ||
        !vr_storage_file_sha256(root, asset.key, file_sha, &file_size, &error) ||
        file_size != asset.size || strcmp(file_sha, asset.sha256) != 0) return false;
    if (stopped(stopping)) return true;
    (void)snprintf(size_text, sizeof(size_text), "%" PRIu64, asset.size);
    if (!vr_db_transaction_begin(database, &transaction, &error)) return false;
    int locked = lock_row(transaction, task_sql, 1, (const char *const[]){receipt->task_id});
    if (locked == 1 && !stopped(stopping))
        locked = lock_row(transaction, flow_sql, 3,
                          (const char *const[]){receipt->workflow_id, receipt->task_id, stage});
    if (locked == 1 && !stopped(stopping))
        locked = lock_row(transaction, job_sql, 5, (const char *const[]){receipt->job_id,
                          receipt->task_id, receipt->workflow_id, receipt->id, stage});
    if (locked != 1 || stopped(stopping)) {
        okay = locked == 0 || stopped(stopping);
        goto done;
    }

    if (!vr_db_transaction_query(transaction, complete_sql, 10, (const char *const[]){
            receipt->id, receipt->task_id, receipt->workflow_id, receipt->job_id,
            receipt->mode, receipt->asset_id, asset.key, asset.sha256, size_text, kind
        }, &result, &error) || !vr_db_result_affected_rows(result, &changed))
        goto done;
    if (changed == 0UL) {
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_query(transaction, current_sql, 1, (const char *const[]){receipt->id},
                                     &result, &error) || vr_db_result_rows(result) != 1U ||
            strcmp(vr_db_result_value(result, 0U, 0U, NULL), "false") != 0) goto done;
    }
    okay = vr_db_transaction_commit(transaction, &error);
    transaction = NULL;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    return okay;
}

/* A pool result owns its connection. Only retain IDs across the scan so
 * recovery (including defer writes) also works with a single connection. */
static bool scan_ids(vr_db_pool *database, const char *sql,
                     char ids[RECOVERY_BATCH_MAX][UUID_TEXT_SIZE], size_t *count,
                     vr_error *error) {
    vr_db_result *rows = NULL;
    if (!vr_db_query_params(database, sql, 0, NULL, &rows, error)) return false;
    *count = vr_db_result_rows(rows);
    bool okay = *count <= RECOVERY_BATCH_MAX;
    for (size_t i = 0U; okay && i < *count; ++i) {
        size_t length;
        const char *id = vr_db_result_value(rows, i, 0U, &length);
        okay = id != NULL && length == UUID_TEXT_SIZE - 1U;
        if (okay) memcpy(ids[i], id, UUID_TEXT_SIZE);
    }
    vr_db_result_free(rows);
    if (!okay) vr_error_set(error, VR_ERROR_INTERNAL, "invalid render recovery ID batch");
    return okay;
}

static void clear_fields(char *fields[RECEIPT_COLUMNS]) {
    for (size_t i = 0U; i < RECEIPT_COLUMNS; ++i) {
        free(fields[i]);
        fields[i] = NULL;
    }
}

/* Refresh eligibility after the scan and own only one receipt's details at
 * a time. A concurrently settled or no longer eligible row is a benign skip. */
static bool load_fields(vr_db_pool *database, const char *sql, const char *id,
                        char *fields[RECEIPT_COLUMNS], vr_error *error) {
    vr_db_result *row = NULL;
    clear_fields(fields);
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){id}, &row, error))
        return false;
    bool okay = true;
    if (vr_db_result_rows(row) != 0U) {
        for (size_t i = 0U; i < RECEIPT_COLUMNS; ++i) {
            const char *value = vr_db_result_value(row, 0U, i, NULL);
            if (value != NULL && (fields[i] = strdup(value)) == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy render recovery receipt");
                okay = false;
                break;
            }
        }
    }
    vr_db_result_free(row);
    return okay;
}

static vr_render_receipt read_receipt(char *const fields[RECEIPT_COLUMNS]) {
    return (vr_render_receipt){
        .id = fields[0],
        .job_id = fields[1],
        .task_id = fields[2],
        .workflow_id = fields[3],
        .mode = fields[4],
        .asset_id = fields[5],
        .render_spec = fields[6],
        .output_json = fields[7],
    };
}

bool vr_render_recovery_tick_interruptible(vr_db_pool *database, const char *root,
                                           size_t *settled, vr_render_recovery_stop stopping,
                                           vr_error *error) {
    static const char expire_slots[] =
        "WITH expired AS (SELECT id FROM render_executions WHERE runtime_engine='rust-v2'"
        " AND state IN ('canceled','paused') AND lease_until<=now()"
        " ORDER BY lease_until,id LIMIT 100 FOR UPDATE SKIP LOCKED)"
        " UPDATE render_executions e SET lease_until=NULL,updated_at=now()"
        " FROM expired WHERE e.id=expired.id";
    static const char resume_paused[] =
        "WITH ready AS (SELECT e.id" NATIVE_AWAITING PARENT_READY
        " AND e.state='paused' AND (e.lease_until IS NULL OR e.lease_until<=now())"
        " ORDER BY e.updated_at,e.id LIMIT 100 FOR UPDATE OF e SKIP LOCKED)"
        " UPDATE render_executions e SET state='queued',lease_until=NULL,error_message=NULL,"
        " updated_at=now(),progress=CASE WHEN e.uploaded_asset_id IS NULL THEN 0 ELSE e.progress END,"
        " worker_id=CASE WHEN e.uploaded_asset_id IS NULL THEN NULL ELSE e.worker_id END,"
        " fence_token=CASE WHEN e.uploaded_asset_id IS NULL THEN NULL ELSE e.fence_token END"
        " FROM ready WHERE e.id=ready.id";
    static const char find_uploads[] =
        "SELECT e.id::text" UPLOAD_READY " ORDER BY e.updated_at,e.id LIMIT 4";
    static const char read_upload[] =
        "SELECT e.id::text,e.job_id::text,e.task_id::text,e.workflow_id::text,e.mode,"
        " e.uploaded_asset_id::text" UPLOAD_READY " AND e.id=$1::uuid";
    static const char defer_upload[] =
        "UPDATE render_executions e SET updated_at=now() WHERE e.id=$1::uuid"
        " AND e.runtime_engine='rust-v2' AND e.uploaded_asset_id IS NOT NULL" EXECUTION_EXPIRED;
    static const char fail_exhausted[] =
        "WITH exhausted AS (SELECT e.id" NATIVE_AWAITING EXECUTION_EXPIRED
        " AND t.status::text NOT IN ('canceled','failed')"
        " AND e.uploaded_asset_id IS NULL AND e.attempt>=5"
        " ORDER BY e.updated_at,e.id LIMIT 100 FOR UPDATE OF e SKIP LOCKED)"
        " UPDATE render_executions e SET state='failed',lease_until=NULL,"
        " error_message='remote render attempt budget exhausted after worker lease expiry',"
        " finished_at=now(),updated_at=now() FROM exhausted WHERE e.id=exhausted.id";
    static const char find_terminal[] =
        "SELECT e.id::text" TERMINAL_READY " ORDER BY e.updated_at,e.id LIMIT 100";
    static const char read_terminal[] =
        "SELECT e.id::text,e.job_id::text,e.task_id::text,e.workflow_id::text,e.mode,"
        " e.uploaded_asset_id::text,e.render_spec::text,e.output_json::text,e.state,e.error_message"
        TERMINAL_READY " AND e.id=$1::uuid";
    static const char defer_terminal[] =
        "UPDATE render_executions SET updated_at=now() WHERE id=$1::uuid"
        " AND runtime_engine='rust-v2' AND state IN ('completed','failed')";
    char ids[RECOVERY_BATCH_MAX][UUID_TEXT_SIZE];
    char *fields[RECEIPT_COLUMNS] = {NULL};
    size_t count;
    bool okay = false;

    *settled = 0U;
    vr_error_clear(error);
    if (stopped(stopping)) goto done;
    if (!execute(database, expire_slots, NULL, error)) goto done;
    if (stopped(stopping)) goto done;
    if (!execute(database, resume_paused, NULL, error)) goto done;
    if (stopped(stopping)) goto done;
    if (!scan_ids(database, find_uploads, ids, &count, error)) goto done;
    for (size_t i = 0U; i < count; ++i) {
        if (stopped(stopping)) goto done;
        if (!load_fields(database, read_upload, ids[i], fields, error)) goto done;
        if (!fields[0]) continue;
        if (stopped(stopping)) goto done;
        vr_render_receipt receipt = read_receipt(fields);
        if (!recover_upload(database, root, &receipt, stopping)) {
            if (stopped(stopping)) goto done;
            (void)fprintf(stderr, "uploaded render recovery deferred: %s\n", receipt.id);
            if (!execute(database, defer_upload, receipt.id, error)) goto done;
        }
    }
    if (stopped(stopping)) goto done;
    if (!execute(database, fail_exhausted, NULL, error)) goto done;
    if (stopped(stopping)) goto done;
    if (!scan_ids(database, find_terminal, ids, &count, error)) goto done;
    for (size_t i = 0U; i < count; ++i) {
        if (stopped(stopping)) goto done;
        if (!load_fields(database, read_terminal, ids[i], fields, error)) goto done;
        if (!fields[0]) continue;
        if (stopped(stopping)) goto done;
        vr_render_receipt receipt = read_receipt(fields);
        const char *state = fields[8];
        int status = 500;
        if (strcmp(state, "completed") == 0) {
            status = vr_render_replay_completed(database, root, &receipt);
        } else {
            const char *message = fields[9];
            if (message == NULL) message = "remote render failed";
            (void)vr_render_settle_failed(database, receipt.job_id, receipt.id,
                                          message, strlen(message), &status);
        }
        if (status == 200) {
            ++*settled;
        } else {
            if (stopped(stopping)) goto done;
            (void)fprintf(stderr, "render receipt recovery deferred: %s (%d)\n", receipt.id, status);
            if (!execute(database, defer_terminal, receipt.id, error)) goto done;
        }
    }
    okay = true;
done:
    clear_fields(fields);
    return okay || stopped(stopping);
}

bool vr_render_recovery_tick(vr_db_pool *database, const char *root,
                             size_t *settled, vr_error *error) {
    return vr_render_recovery_tick_interruptible(database, root, settled, NULL, error);
}
