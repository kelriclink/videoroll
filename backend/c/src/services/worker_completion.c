#define _POSIX_C_SOURCE 200809L

#include "videoroll/render_management.h"
#include "render_receipt.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VR_WORKER_COMPLETE_BODY_LIMIT (2U * 1024U * 1024U)
#define VR_WORKER_COMPLETE_OUTPUT_LIMIT (128U * 1024U)
#define VR_WORKER_COMPLETE_JSON_LIMIT (4U * 1024U * 1024U)

static bool completion_cell_copy(const vr_db_result *result, size_t row,
                                 size_t column, char *output,
                                 size_t output_capacity, bool nullable,
                                 bool *is_null) {
    const char *value;
    size_t length = 0U;
    if (result == NULL || output == NULL || output_capacity == 0U ||
        is_null == NULL || row >= vr_db_result_rows(result) ||
        column >= vr_db_result_columns(result)) return false;
    *is_null = vr_db_result_is_null(result, row, column);
    if (*is_null) {
        if (!nullable) return false;
        output[0] = '\0';
        return true;
    }
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length >= output_capacity) return false;
    memcpy(output, value, length);
    output[length] = '\0';
    return true;
}

static bool completion_copy_json(const vr_db_result *result,
                                 char **json, size_t *json_length) {
    const char *value;
    size_t length = 0U;
    char *copy;
    if (result == NULL || json == NULL || json_length == NULL ||
        vr_db_result_rows(result) != 1U ||
        vr_db_result_is_null(result, 0U, 0U)) return false;
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || length > VR_WORKER_COMPLETE_JSON_LIMIT) return false;
    copy = malloc(length + 1U);
    if (copy == NULL) return false;
    memcpy(copy, value, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool completion_copy_cell_alloc(const vr_db_result *result,
                                       size_t row, size_t column,
                                       char **value, size_t *value_length,
                                       bool nullable) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (result == NULL || value == NULL || value_length == NULL ||
        row >= vr_db_result_rows(result) ||
        column >= vr_db_result_columns(result)) return false;
    if (vr_db_result_is_null(result, row, column)) {
        if (!nullable) return false;
        *value = NULL;
        *value_length = 0U;
        return true;
    }
    raw = vr_db_result_value(result, row, column, &length);
    if (raw == NULL || length > VR_WORKER_COMPLETE_JSON_LIMIT) return false;
    copy = malloc(length + 1U);
    if (copy == NULL) return false;
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *value = copy;
    *value_length = length;
    return true;
}

static bool completion_tx_command(vr_db_transaction *transaction,
                                  const char *sql, int parameter_count,
                                  const char *const parameters[],
                                  bool require_one) {
    vr_db_result *result = NULL;
    vr_error error;
    unsigned long affected = 0UL;
    bool succeeded = false;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, &error)) goto done;
    if (!vr_db_result_affected_rows(result, &affected) ||
        (require_one && affected != 1UL)) goto done;
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool completion_tx_boolean(vr_db_transaction *transaction,
                                  const char *sql, int parameter_count,
                                  const char *const parameters[], bool *value) {
    vr_db_result *result = NULL;
    const char *raw;
    vr_error error;
    bool okay = false;
    if (value == NULL ||
        !vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, &error) ||
        vr_db_result_rows(result) != 1U) goto done;
    raw = vr_db_result_value(result, 0U, 0U, NULL);
    if (raw == NULL) goto done;
    if (strcmp(raw, "t") == 0 || strcmp(raw, "true") == 0) *value = true;
    else if (strcmp(raw, "f") == 0 || strcmp(raw, "false") == 0) *value = false;
    else goto done;
    okay = true;
done:
    vr_db_result_free(result);
    return okay;
}

static bool completion_uuid_normalize(const char *source, size_t length,
                                      char output[37]) {
    size_t index;
    if (source == NULL || output == NULL || length != 36U) return false;
    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)source[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != (unsigned char)'-') return false;
            output[index] = '-';
        } else if ((byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
                   (byte >= (unsigned char)'a' && byte <= (unsigned char)'f')) {
            output[index] = (char)byte;
        } else if (byte >= (unsigned char)'A' && byte <= (unsigned char)'F') {
            output[index] = (char)(byte + ((unsigned char)'a' - (unsigned char)'A'));
        } else {
            return false;
        }
    }
    output[36] = '\0';
    return true;
}

static bool completion_fence_matches(const char *saved, const char *received,
                                     size_t received_length) {
    size_t saved_length = saved == NULL ? 0U : strlen(saved);
    return received != NULL && received_length != 0U &&
        saved_length == received_length &&
        vr_crypto_constant_time_equal((const unsigned char *)saved,
                                      (const unsigned char *)received,
                                      received_length);
}

static bool completion_object_string(const vr_json_document *document,
                                     vr_json_value object, const char *key,
                                     char **output, size_t *output_length) {
    vr_json_value value;
    const char *text;
    size_t length = 0U;
    char *copy;
    if (document == NULL || object == NULL || key == NULL || output == NULL ||
        output_length == NULL) return false;
    value = vr_json_object_get_value(document, object, key);
    if (!vr_json_value_is_string(document, value, &text, &length) ||
        memchr(text, '\0', length) != NULL) return false;
    copy = malloc(length + 1U);
    if (copy == NULL) return false;
    memcpy(copy, text, length);
    copy[length] = '\0';
    *output = copy;
    *output_length = length;
    return true;
}

static bool completion_output_key(const char *task_id, const char *execution_id,
                                  const char *mode, char output[192]) {
    const char *extension = strcmp(mode, "soft_sub") == 0 ? "mkv" : "mp4";
    int written = snprintf(output, 192U, "v2/render/%s/remote-%s.%s",
                           task_id, execution_id, extension);
    return written > 0 && written < 192;
}

static bool completion_key_matches(const char *task_id, const char *execution_id,
                                   const char *mode, const char *key) {
    char expected[192];
    char legacy[192];
    int written;
    if (!completion_output_key(task_id, execution_id, mode, expected)) return false;
    if (strcmp(expected, key) == 0) return true;
    if (strcmp(mode, "soft_sub") != 0) return false;
    written = snprintf(legacy, sizeof(legacy), "v2/render/%s/remote-%s.mp4",
                       task_id, execution_id);
    return written > 0 && (size_t)written < sizeof(legacy) &&
        strcmp(legacy, key) == 0;
}

/* Reopen through the safe storage walker: fstat on the hashed descriptor
 * alone cannot detect a concurrent rename over the registered key. */
bool vr_receipt_asset_unchanged(const char *root, const vr_receipt_asset *asset) {
    vr_error error;
    uint64_t size;
    struct stat now;
    const struct stat *before = &asset->identity;
    int fd = vr_storage_open_file(root, asset->key, &size, &error);
    if (fd < 0) return false;
    bool okay = fstat(fd, &now) == 0 && size == asset->size &&
        now.st_dev == before->st_dev && now.st_ino == before->st_ino &&
        now.st_size == before->st_size &&
        now.st_mtim.tv_sec == before->st_mtim.tv_sec && now.st_mtim.tv_nsec == before->st_mtim.tv_nsec &&
        now.st_ctim.tv_sec == before->st_ctim.tv_sec && now.st_ctim.tv_nsec == before->st_ctim.tv_nsec;
    (void)close(fd);
    return okay;
}

static bool completion_receipt_json(vr_db_pool *database,
                                    const char *execution_id,
                                    const char *asset_id,
                                    const char *storage_key,
                                    const char *mode,
                                    char **json, size_t *json_length) {
    static const char query[] =
        "SELECT jsonb_build_object('remote_execution_id',$1::uuid,'asset_id',$2::uuid,"
        "'storage_key',$3::text,'mode',$4::text,'remote_completed',true)::text";
    vr_db_result *result = NULL;
    vr_error error;
    bool okay = false;
    if (!vr_db_query_params(database, query, 4,
            (const char *const[]){execution_id, asset_id, storage_key, mode},
            &result, &error)) goto done;
    okay = completion_copy_json(result, json, json_length);
done:
    vr_db_result_free(result);
    return okay;
}

static bool completion_receipt_matches(const vr_json_document *document,
                                       const char *execution_id,
                                       const char *asset_id,
                                       const char *storage_key,
                                       const char *mode) {
    static const char *const keys[] = {
        "remote_execution_id", "asset_id", "storage_key", "mode", "remote_completed"
    };
    vr_json_value root;
    const char *execution_text;
    const char *asset_text = NULL;
    const char *key_text;
    const char *mode_text;
    size_t execution_length = 0U;
    size_t asset_length = 0U;
    size_t key_length = 0U;
    size_t mode_length = 0U;
    bool remote_completed = false;
    char normalized_execution[37];
    char normalized_asset[37];
    bool asset_is_null;
    if (document == NULL || !vr_json_root_is_object(document)) return false;
    root = vr_json_root_value(document);
    if (!vr_json_object_has_only_keys(document, keys, sizeof(keys) / sizeof(keys[0])) ||
        !vr_json_object_string(document, "remote_execution_id", &execution_text,
                               &execution_length) ||
        !completion_uuid_normalize(execution_text, execution_length,
                                   normalized_execution) ||
        strcmp(normalized_execution, execution_id) != 0 ||
        !vr_json_object_string(document, "storage_key", &key_text, &key_length) ||
        key_length != strlen(storage_key) || memcmp(key_text, storage_key, key_length) != 0 ||
        !vr_json_object_string(document, "mode", &mode_text, &mode_length) ||
        mode_length != strlen(mode) || memcmp(mode_text, mode, mode_length) != 0 ||
        !vr_json_object_bool(document, "remote_completed", &remote_completed) ||
        !remote_completed) return false;
    vr_json_value asset_value = vr_json_object_get_value(document, root, "asset_id");
    asset_is_null = vr_json_value_is_null(document, asset_value);
    if (asset_id == NULL) return asset_is_null;
    if (asset_is_null ||
        !vr_json_value_is_string(document, asset_value, &asset_text, &asset_length) ||
        !completion_uuid_normalize(asset_text, asset_length, normalized_asset)) return false;
    return strcmp(normalized_asset, asset_id) == 0;
}

static bool completion_receipt_retired(vr_db_pool *database,
                                       const char *execution_id,
                                       const char *task_id,
                                       const char *job_id,
                                       const char *workflow_id,
                                       const char *mode,
                                       const char *requested_asset_id,
                                       bool *retired) {
    static const char query[] =
        "SELECT e.output_json::text FROM render_executions e"
        " JOIN operation_inbox j ON j.id=e.job_id"
        " WHERE e.id=$1::uuid AND e.task_id=$2::uuid AND e.job_id=$3::uuid"
        " AND e.workflow_id=$4::uuid AND e.mode=$5 AND e.runtime_engine='rust-v2'"
        " AND e.state='completed' AND e.uploaded_asset_id IS NULL AND e.finished_at IS NOT NULL"
        " AND e.metrics->'resource_retired'='true'::jsonb"
        " AND j.task_id=$2::uuid AND j.workflow_id=$4::uuid AND j.runtime_engine='rust-v2'"
        " AND j.status='succeeded' AND j.stage=CASE WHEN $5='dub_burn_in'"
        " THEN 'dubbing' ELSE 'render' END AND j.external_ticket=$1::text"
        " AND j.result_json=e.output_json";
    vr_db_result *result = NULL;
    vr_json_document *receipt = NULL;
    vr_error error;
    char *saved = NULL;
    size_t saved_length = 0U;
    bool okay = false;
    *retired = false;
    if (!vr_db_query_params(database, query, 5,
            (const char *const[]){execution_id, task_id, job_id, workflow_id, mode},
            &result, &error)) goto done;
    if (vr_db_result_rows(result) == 0U) {
        okay = true;
        goto done;
    }
    if (!completion_copy_json(result, &saved, &saved_length) ||
        !vr_json_parse(saved, saved_length, VR_WORKER_COMPLETE_JSON_LIMIT,
                       &receipt, &error)) goto done;
    const char *asset_text = NULL;
    size_t asset_length = 0U;
    char asset_id[37];
    vr_json_value asset_value = vr_json_object_get_value(
        receipt, vr_json_root_value(receipt), "asset_id");
    if (!vr_json_value_is_string(receipt, asset_value, &asset_text, &asset_length) ||
        !completion_uuid_normalize(asset_text, asset_length, asset_id)) goto done;
    char saved_key[2048];
    const char *key_text = NULL;
    size_t key_length = 0U;
    if (!vr_json_object_string(receipt, "storage_key", &key_text, &key_length) ||
        key_length >= sizeof(saved_key)) goto done;
    memcpy(saved_key, key_text, key_length);
    saved_key[key_length] = '\0';
    if (!completion_key_matches(task_id, execution_id, mode, saved_key)) goto done;
    if (requested_asset_id != NULL && strcmp(requested_asset_id, asset_id) != 0) {
        okay = true;
        goto done;
    }
    if (!completion_receipt_matches(receipt, execution_id, asset_id,
                                    saved_key, mode)) goto done;
    *retired = true;
    okay = true;
done:
    free(saved);
    vr_json_document_free(receipt);
    vr_db_result_free(result);
    return okay;
}

bool vr_artifact_verify_for_settlement(vr_db_pool *database, const char *root,
                                       const vr_render_receipt *receipt,
                                       const char *noop_key, bool registering,
                                       vr_receipt_asset *asset) {
    /* A first noop promotes the registered raw input. All committed outputs,
     * including noop replays, must also have a live workflow pin. */
    static const char query[] =
        "SELECT a.storage_key,a.sha256,a.size_bytes::text FROM assets a"
        " WHERE a.task_id=$1::uuid AND a.kind::text=$2"
        " AND (($3::uuid IS NOT NULL AND a.id=$3::uuid) OR ($3::uuid IS NULL AND a.storage_key=$4))"
        " AND ($2='video_raw' OR EXISTS(SELECT 1 FROM storage_objects o"
        " JOIN storage_object_refs r ON r.storage_key=o.storage_key"
        " WHERE o.storage_key=a.storage_key AND o.state='live' AND o.checksum_sha256=a.sha256"
        " AND o.size_bytes=a.size_bytes AND r.owner_type='workflow' AND r.owner_id=$5::uuid AND r.role=$2))";
    vr_db_result *result = NULL;
    vr_error error;
    bool is_null = false;
    bool okay = false;
    char size_text[32];
    bool noop = strcmp(receipt->mode, "noop") == 0;
    const char *kind = noop && registering ? "video_raw" :
        (strcmp(receipt->mode, "dub_burn_in") == 0 ? "video_dubbed" : "video_final");
    if (noop != (noop_key != NULL) || noop != (receipt->asset_id == NULL)) return false;
    if (!vr_db_query_params(database, query, 5, (const char *const[]){receipt->task_id,
            kind, receipt->asset_id, noop_key, receipt->workflow_id}, &result, &error) ||
        vr_db_result_rows(result) != 1U ||
        !completion_cell_copy(result, 0U, 0U, asset->key, sizeof(asset->key), false, &is_null) ||
        (!noop && !completion_key_matches(receipt->task_id, receipt->id,
                                           receipt->mode, asset->key))) goto done;
    {
        char *end = NULL;
        unsigned long long parsed;
        if (!completion_cell_copy(result, 0U, 1U, asset->sha256, sizeof(asset->sha256),
                                  false, &is_null) || strlen(asset->sha256) != 64U ||
            !completion_cell_copy(result, 0U, 2U, size_text, sizeof(size_text),
                                  false, &is_null)) goto done;
        errno = 0;
        parsed = strtoull(size_text, &end, 10);
        if (errno != 0 || end == size_text || *end != '\0' || parsed == 0ULL ||
            parsed > (unsigned long long)INT64_MAX) goto done;
        asset->size = (uint64_t)parsed;
    }
    okay = true;
done:
    vr_db_result_free(result);
    if (!okay) return false;
    uint64_t size;
    char sha[65];
    int fd = vr_storage_open_file(root, asset->key, &size, &error);
    if (fd < 0) return false;
    okay = size == asset->size && fstat(fd, &asset->identity) == 0 &&
        vr_storage_fd_sha256(fd, sha, &size, &error) && size == asset->size &&
        strcmp(sha, asset->sha256) == 0 && vr_receipt_asset_unchanged(root, asset);
    (void)close(fd);
    return okay;
}

static bool completion_p2_settlement(vr_db_transaction *transaction,
                                     const char *job_id, const char *task_id,
                                     const char *workflow_id,
                                     const char *execution_id,
                                     const char *asset_id,
                                     const char *storage_key,
                                     const char *result_json) {
    static const char update[] =
        "UPDATE operation_inbox j SET"
        " dubbing_source_video_key=e.render_spec#>>'{request,input_key}',"
        " dubbing_source_srt_key=e.render_spec#>>'{request,dubbing_source_srt_key}',"
        " dubbing_output_video_key=$5,dubbing_model_job_id="
        " (e.render_spec#>>'{request,dubbing_model_job_id}')::uuid,"
        " dubbing_model_status='succeeded',dubbing_run_created_at=now()"
        " FROM render_executions e WHERE j.id=$1::uuid AND j.stage='dubbing'"
        " AND j.status='awaiting' AND j.dubbing_model_status IS NULL"
        " AND j.task_id=$2::uuid AND j.workflow_id=$3::uuid AND j.runtime_engine='rust-v2'"
        " AND e.id=$4::uuid AND e.job_id=j.id AND e.task_id=j.task_id"
        " AND e.workflow_id=j.workflow_id AND e.runtime_engine='rust-v2'"
        " AND e.state='completed' AND e.mode='dub_burn_in' AND e.uploaded_asset_id=$6::uuid"
        " AND e.output_json=$7::jsonb"
        " AND jsonb_typeof(e.render_spec#>'{request,input_key}')='string'"
        " AND jsonb_typeof(e.render_spec#>'{request,dubbing_source_srt_key}')='string'"
        " AND jsonb_typeof(e.render_spec#>'{request,dubbing_model_job_id}')='string'"
        " AND EXISTS(SELECT 1 FROM assets a WHERE a.id=$6::uuid AND a.task_id=$2::uuid"
        " AND a.kind::text='video_dubbed' AND a.storage_key=$5)"
        " AND $7::jsonb->>'remote_execution_id'=$4::text"
        " AND $7::jsonb->>'asset_id'=$6::text AND $7::jsonb->>'storage_key'=$5"
        " AND $7::jsonb->>'mode'='dub_burn_in'"
        " AND $7::jsonb->'remote_completed'='true'::jsonb";
    return completion_tx_command(transaction, update, 7,
        (const char *const[]){job_id, task_id, workflow_id, execution_id,
                              storage_key, asset_id, result_json}, true);
}

static const char task_rendered_sql[] =
    "UPDATE tasks SET status='rendered'::task_status,updated_at=now()"
    " WHERE id=$1::uuid AND status::text IN"
    " ('created','ingested','downloaded','audio_extracted','asr_done','translated','subtitle_ready')";

static bool completion_settle_external(vr_db_pool *database, const char *root,
                                       const vr_receipt_asset *verified,
                                       const char *job_id,
                                       const char *ticket,
                                       const char *result_json,
                                       size_t result_length,
                                       int *status) {
    static const char peek_sql[] =
        "SELECT task_id::text,workflow_id::text,stage,generation::text"
        " FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-v2'";
    static const char task_lock_sql[] =
        "SELECT upper(status::text) FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock_sql[] =
        "SELECT state,current_stage,request_json::text FROM pipeline_runs"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND engine='rust-v2' FOR UPDATE";
    static const char job_lock_sql[] =
        "SELECT j.status,j.external_ticket,COALESCE(j.result_json=$4::jsonb,false)::text"
        VR_RENDER_JOB_PARENT " AND j.stage=$5 AND j.generation=$6::int"
        " AND (j.status='succeeded' OR (j.status='awaiting'" VR_RENDER_CURRENT_PARENT ")) FOR UPDATE OF j";
    /* Rebind the hashed bytes to the locked parent. The upload or its pin
     * may have been replaced while SHA-256 ran outside the transaction. */
    static const char evidence_sql[] =
        "SELECT e.id FROM render_executions e JOIN assets a ON a.task_id=e.task_id"
        " AND (a.id=e.uploaded_asset_id OR (e.mode='noop' AND e.uploaded_asset_id IS NULL))"
        " JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
        " JOIN storage_object_refs r ON r.storage_key=a.storage_key AND r.owner_type='workflow'"
        " AND r.owner_id=e.workflow_id AND r.role=a.kind::text"
        " WHERE e.id=$1::uuid AND e.task_id=$2::uuid AND e.workflow_id=$3::uuid AND e.job_id=$4::uuid"
        " AND e.state='completed' AND e.runtime_engine='rust-v2' AND a.storage_key=$5"
        " AND (e.mode='dub_burn_in')=($9='dubbing')"
        " AND a.sha256=$6 AND a.size_bytes=$7::bigint AND o.checksum_sha256=$6 AND o.size_bytes=$7::bigint"
        " AND a.kind::text=CASE WHEN e.mode='dub_burn_in' THEN 'video_dubbed' ELSE 'video_final' END"
        " AND e.mode=$8::jsonb->>'mode' AND e.uploaded_asset_id IS NOT DISTINCT FROM ($8::jsonb->>'asset_id')::uuid"
        " FOR UPDATE OF e FOR SHARE OF a,o,r";
    static const char p2_pending_sql[] =
        "SELECT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1::uuid"
        " AND runtime_engine='rust-v2' AND mode='dub_burn_in')";
    static const char p2_execution_lock_sql[] =
        "SELECT id FROM render_executions WHERE id=$1::uuid AND job_id=$2::uuid"
        " AND task_id=$3::uuid AND workflow_id=$4::uuid"
        " AND runtime_engine='rust-v2' AND state='completed' AND mode='dub_burn_in'"
        " FOR UPDATE";
    static const char job_update_sql[] =
        "UPDATE operation_inbox SET status='succeeded',result_json=$1::jsonb,last_error=NULL,"
        " lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$2::uuid AND status='awaiting' AND external_ticket=$3";
    static const char job_event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.succeeded',"
        " jsonb_build_object('stage',$3::text,'result',$4::jsonb))";
    static const char remove_post_publish_sql[] =
        "UPDATE pipeline_runs SET request_json=request_json-'post_publish_p2',updated_at=now()"
        " WHERE id=$1::uuid AND engine='rust-v2'";
    static const char workflow_success_sql[] =
        "UPDATE pipeline_runs SET state='succeeded',updated_at=now()"
        " WHERE id=$1::uuid AND engine='rust-v2' AND generation=$2::int AND state='running' AND current_stage='dubbing'";
    static const char workflow_event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3::text,'{}'::jsonb)";
    /* Neither serial handoff nor parallel P1 -> publish may adopt an
     * existing operation. A conflict or suppressed insert yields no cursor. */
    static const char advance_sql[] =
        "WITH next AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,$4::integer,"
        " 'vr2:'||$1::text||':'||$3||':'||$4,'{}'::jsonb,"
        " CASE WHEN $3='publish' THEN 1 ELSE 5 END,'rust-v2')"
        " ON CONFLICT(operation_key) DO NOTHING RETURNING *)"
        " UPDATE pipeline_runs w SET current_stage=n.stage,updated_at=now() FROM next n"
        " WHERE w.id=$1::uuid AND w.task_id=$2::uuid AND w.engine='rust-v2' AND w.generation=$4::int"
        " AND w.state='running' AND w.current_stage=$5 AND n.workflow_id=w.id AND n.task_id=w.task_id"
        " AND n.stage=$3 AND n.generation=w.generation AND n.runtime_engine='rust-v2' AND n.status='pending'"
        " AND n.operation_key='vr2:'||w.id::text||':'||n.stage||':'||w.generation::text RETURNING w.id";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_json_document *result_document = NULL;
    vr_json_document *configuration = NULL;
    vr_error error;
    char task_id[37];
    char workflow_id[37];
    char peek_stage[48];
    char generation[32];
    char task_state[48];
    char workflow_state[48];
    char current_stage[48];
    char job_state[48];
    char old_ticket[1100];
    char result_matches[16];
    char *configuration_json = NULL;
    size_t configuration_length = 0U;
    bool is_null = false;
    bool p2_pending = false;
    bool succeeded = false;
    int code = 500;

    if (!vr_json_parse(result_json, result_length, VR_WORKER_COMPLETE_JSON_LIMIT,
                       &result_document, &error) ||
        !vr_json_root_is_object(result_document)) goto done;
    if (!vr_db_transaction_begin(database, &transaction, &error)) goto done;
    if (!vr_db_transaction_query(transaction, peek_sql, 1,
            (const char *const[]){job_id}, &result, &error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !completion_cell_copy(result, 0U, 0U, task_id, sizeof(task_id), false,
                              &is_null) ||
        !completion_cell_copy(result, 0U, 1U, workflow_id, sizeof(workflow_id),
                              false, &is_null) ||
        !completion_cell_copy(result, 0U, 2U, peek_stage, sizeof(peek_stage),
                              false, &is_null) ||
        !completion_cell_copy(result, 0U, 3U, generation, sizeof(generation),
                              false, &is_null)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(peek_stage, "render") != 0 && strcmp(peek_stage, "dubbing") != 0) {
        code = 422;
        goto done;
    }
    if (!vr_db_transaction_query(transaction, task_lock_sql, 1,
            (const char *const[]){task_id}, &result, &error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !completion_cell_copy(result, 0U, 0U, task_state, sizeof(task_state),
                              false, &is_null)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, workflow_lock_sql, 2,
            (const char *const[]){workflow_id, task_id}, &result, &error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !completion_cell_copy(result, 0U, 0U, workflow_state,
                              sizeof(workflow_state), false, &is_null) ||
        !completion_cell_copy(result, 0U, 1U, current_stage,
                              sizeof(current_stage), false, &is_null) ||
        !completion_copy_cell_alloc(result, 0U, 2U, &configuration_json,
                                    &configuration_length, false)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_json_parse(configuration_json, configuration_length,
                       VR_WORKER_COMPLETE_JSON_LIMIT, &configuration, &error) ||
        !vr_json_root_is_object(configuration)) goto done;
    if (!vr_db_transaction_query(transaction, job_lock_sql, 6,
            (const char *const[]){job_id, task_id, workflow_id, result_json, peek_stage, generation},
            &result, &error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !completion_cell_copy(result, 0U, 0U, job_state, sizeof(job_state),
                              false, &is_null) ||
        !completion_cell_copy(result, 0U, 1U, old_ticket, sizeof(old_ticket),
                              true, &is_null) ||
        !completion_cell_copy(result, 0U, 2U, result_matches,
                              sizeof(result_matches), false, &is_null)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    char size_text[32];
    (void)snprintf(size_text, sizeof(size_text), "%llu", (unsigned long long)verified->size);
    if (!vr_db_transaction_query(transaction, evidence_sql, 9, (const char *const[]){
            ticket, task_id, workflow_id, job_id, verified->key, verified->sha256,
            size_text, result_json, peek_stage}, &result, &error)) goto done;
    if (strcmp(old_ticket, ticket) != 0 || vr_db_result_rows(result) != 1U ||
        !vr_receipt_asset_unchanged(root, verified)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(job_state, "succeeded") == 0) {
        if (strcmp(result_matches, "true") != 0) {
            code = 409;
            goto done;
        }
        if (!vr_db_transaction_commit(transaction, &error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        succeeded = true;
        code = 200;
        goto done;
    }
    if (strcmp(job_state, "awaiting") != 0 ||
        strcmp(workflow_state, "running") != 0 ||
        strcmp(task_state, "CANCELED") == 0) {
        code = 409;
        goto done;
    }
    if (strcmp(peek_stage, "dubbing") == 0) {
        if (!completion_tx_boolean(transaction, p2_pending_sql, 1,
                (const char *const[]){job_id}, &p2_pending)) goto done;
        vr_json_value result_mode_value = vr_json_object_get_value(
            result_document, vr_json_root_value(result_document), "mode");
        const char *result_mode = NULL;
        size_t result_mode_length = 0U;
        bool is_p2_result = vr_json_value_is_string(
            result_document, result_mode_value, &result_mode, &result_mode_length) &&
            result_mode_length == strlen("dub_burn_in") &&
            memcmp(result_mode, "dub_burn_in", result_mode_length) == 0;
        if (p2_pending || is_p2_result) {
            const char *execution_text;
            const char *asset_text;
            const char *key_text;
            const char *receipt_mode;
            size_t execution_length = 0U;
            size_t asset_length = 0U;
            size_t key_length = 0U;
            size_t receipt_mode_length = 0U;
            char execution[37];
            char asset[37];
            char expected_key[192];
            bool remote_completed = false;
            if (!is_p2_result ||
                !vr_json_object_string(result_document, "remote_execution_id",
                                       &execution_text, &execution_length) ||
                !completion_uuid_normalize(execution_text, execution_length, execution) ||
                !vr_json_object_string(result_document, "asset_id", &asset_text,
                                       &asset_length) ||
                !completion_uuid_normalize(asset_text, asset_length, asset) ||
                !vr_json_object_string(result_document, "storage_key", &key_text,
                                       &key_length) ||
                !vr_json_object_string(result_document, "mode", &receipt_mode,
                                       &receipt_mode_length) ||
                receipt_mode_length != strlen("dub_burn_in") ||
                !vr_json_object_bool(result_document, "remote_completed",
                                     &remote_completed) || !remote_completed ||
                !completion_output_key(task_id, execution, "dub_burn_in", expected_key) ||
                key_length != strlen(expected_key) ||
                memcmp(key_text, expected_key, key_length) != 0) {
                code = 409;
                goto done;
            }
            if (!vr_db_transaction_query(transaction, p2_execution_lock_sql, 4,
                    (const char *const[]){execution, job_id, task_id, workflow_id},
                    &result, &error)) goto done;
            if (vr_db_result_rows(result) != 1U) {
                code = 409;
                goto done;
            }
            vr_db_result_free(result);
            result = NULL;
            if (!completion_p2_settlement(transaction, job_id, task_id,
                                          workflow_id, execution, asset,
                                          expected_key, result_json)) {
                code = 409;
                goto done;
            }
        }
    }
    /* An uploaded P1 (unlike a noop) only registered an asset in the first
     * transaction. Promote the task with its handoff, never on a collision. */
    if (!strcmp(peek_stage, "render") && strcmp(task_state, "RENDERED") != 0 &&
        !completion_tx_command(transaction, task_rendered_sql, 1,
                               (const char *const[]){task_id}, true)) goto done;
    if (!completion_tx_command(transaction, job_update_sql, 3,
            (const char *const[]){result_json, job_id, ticket}, true) ||
        !completion_tx_command(transaction, job_event_sql, 4,
            (const char *const[]){workflow_id, job_id, peek_stage, result_json}, true)) goto done;
    vr_json_value config_root = vr_json_root_value(configuration);
    vr_json_value post_publish = vr_json_object_get_value(
        configuration, config_root, "post_publish_p2");
    const char *post_publish_value = NULL;
    size_t post_publish_length = 0U;
    bool post_publish_p2 = vr_json_value_is_string(
        configuration, post_publish, &post_publish_value, &post_publish_length);
    (void)post_publish_value;
    (void)post_publish_length;
    if (strcmp(peek_stage, "dubbing") == 0 && post_publish_p2) {
        if (vr_json_object_has(result_document, "skipped") &&
            !completion_tx_command(transaction, remove_post_publish_sql, 1,
                                   (const char *const[]){workflow_id}, true)) goto done;
        if (!completion_tx_command(transaction, workflow_success_sql, 2,
                                   (const char *const[]){workflow_id, generation}, true) ||
            !completion_tx_command(transaction, workflow_event_sql, 3,
                (const char *const[]){workflow_id, job_id,
                    "workflow.post_publish_dubbing_completed"}, true)) goto done;
        if (!vr_db_transaction_commit(transaction, &error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        succeeded = true;
        code = 200;
        goto done;
    }
    bool parallel_echo = false;
    bool parallel_youdub = false;
    vr_json_value parallel_echo_value = vr_json_object_get_value(
        configuration, config_root, "parallel_echo");
    vr_json_value parallel_youdub_value = vr_json_object_get_value(
        configuration, config_root, "parallel_youdub");
    (void)vr_json_value_is_bool(configuration, parallel_echo_value, &parallel_echo);
    (void)vr_json_value_is_bool(configuration, parallel_youdub_value, &parallel_youdub);
    const char *next_stage = strcmp(peek_stage, "render") == 0 ? "dubbing" : "publish";
    if (parallel_echo || parallel_youdub) {
        if (strcmp(peek_stage, "render") == 0) {
            next_stage = "publish";
        } else {
            if (strcmp(current_stage, "dubbing") == 0 &&
                !completion_tx_command(transaction, workflow_success_sql, 2,
                                       (const char *const[]){workflow_id, generation}, true)) goto done;
            if (!completion_tx_command(transaction, workflow_event_sql, 3,
                    (const char *const[]){workflow_id, job_id,
                        "workflow.parallel_dubbing_completed"}, true)) goto done;
            if (!vr_db_transaction_commit(transaction, &error)) {
                transaction = NULL;
                goto done;
            }
            transaction = NULL;
            succeeded = true;
            code = 200;
            goto done;
        }
    }
    if (!vr_db_transaction_query(transaction, advance_sql, 5,
            (const char *const[]){workflow_id, task_id, next_stage, generation, peek_stage},
            &result, &error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, &error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = true;
    code = 200;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    vr_json_document_free(result_document);
    vr_json_document_free(configuration);
    free(configuration_json);
    if (status != NULL) *status = succeeded ? 200 : code;
    return succeeded;
}

static bool completion_spec_input_key(const char *spec_json,
                                      char **key, size_t *key_length) {
    vr_json_document *spec = NULL;
    vr_error error;
    vr_json_value root;
    vr_json_value request;
    bool okay = false;
    if (spec_json == NULL || key == NULL || key_length == NULL ||
        !vr_json_parse(spec_json, strlen(spec_json), VR_WORKER_COMPLETE_JSON_LIMIT,
                       &spec, &error) || !vr_json_root_is_object(spec)) goto done;
    root = vr_json_root_value(spec);
    request = vr_json_object_get_value(spec, root, "request");
    if (!vr_json_value_is_object(spec, request) ||
        !completion_object_string(spec, request, "input_key", key, key_length) ||
        *key_length == 0U) goto done;
    okay = true;
done:
    if (!okay && key != NULL) {
        free(*key);
        *key = NULL;
        if (key_length != NULL) *key_length = 0U;
    }
    vr_json_document_free(spec);
    return okay;
}

int vr_render_replay_completed(vr_db_pool *database, const char *storage_root,
                               const vr_render_receipt *receipt) {
    const bool noop = strcmp(receipt->mode, "noop") == 0;
    const char *asset_id = noop ? NULL : receipt->asset_id;
    const char *key;
    char *input_key = NULL;
    size_t input_key_length = 0U;
    vr_receipt_asset asset;
    vr_json_document *saved = NULL;
    char *expected = NULL;
    size_t expected_length = 0U;
    vr_error error;
    int status = 409;

    if (noop && !completion_spec_input_key(receipt->render_spec, &input_key,
                                           &input_key_length)) goto done;
    if (!vr_artifact_verify_for_settlement(database, storage_root, receipt, input_key,
                                           false, &asset)) goto done;
    key = asset.key;

    status = 500;
    if (receipt->output_json == NULL ||
        !vr_json_parse(receipt->output_json, strlen(receipt->output_json),
                       VR_WORKER_COMPLETE_JSON_LIMIT, &saved, &error) ||
        !completion_receipt_json(database, receipt->id, asset_id, key, receipt->mode,
                                 &expected, &expected_length)) goto done;
    /* Both strings are PostgreSQL's text representation of JSONB. */
    if (vr_json_object_has(saved, "remote_completed") &&
        strcmp(receipt->output_json, expected) != 0) {
        status = 409;
        goto done;
    }
    (void)completion_settle_external(database, storage_root, &asset, receipt->job_id, receipt->id,
                                     expected, expected_length, &status);
done:
    vr_json_document_free(saved);
    free(input_key);
    free(expected);
    return status;
}

static bool completion_execution_json(vr_db_pool *database,
                                      const char *execution_id,
                                      char **response,
                                      size_t *response_length) {
    static const char query[] =
        "SELECT jsonb_build_object('id',id,'render_job_id',job_id,'worker_id',worker_id,"
        "'attempt',attempt,'fence_token',COALESCE(fence_token,''),'state',state,"
        "'transfer_mode','http','progress',progress,'lease_until',lease_until,"
        "'render_spec',render_spec)::text FROM render_executions"
        " WHERE id=$1::uuid AND runtime_engine='rust-v2'";
    vr_db_result *result = NULL;
    vr_error error;
    bool okay = false;
    if (!vr_db_query_params(database, query, 1,
            (const char *const[]){execution_id}, &result, &error)) goto done;
    okay = completion_copy_json(result, response, response_length);
done:
    vr_db_result_free(result);
    return okay;
}

int vr_worker_execution_complete(vr_db_pool *database, const char *storage_root,
                                 const char *execution_id_value,
                                 const char *credential_hash, const char *body,
                                 size_t body_length, char **response) {
    static const char initial_sql[] =
        "SELECT e.state,e.job_id::text,e.task_id::text,e.workflow_id::text,e.mode,"
        " COALESCE(e.fence_token,''),e.uploaded_asset_id::text,e.render_spec::text,"
        " e.output_json::text,e.worker_id::text,COALESCE(e.lease_until>clock_timestamp(),false)"
        " FROM render_executions e JOIN render_workers w ON w.id=e.worker_id"
        " WHERE e.id=$1::uuid AND e.runtime_engine='rust-v2'"
        " AND w.runtime_engine='rust-v2' AND w.enabled=true"
        " AND w.credential_revoked_at IS NULL AND w.credential_hash=$2";
    static const char task_lock_sql[] =
        "SELECT runtime_owner,status::text FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock_sql[] =
        "SELECT state,current_stage FROM pipeline_runs WHERE id=$1::uuid"
        " AND task_id=$2::uuid AND engine='rust-v2' FOR UPDATE";
    static const char job_lock_sql[] =
        "SELECT j.status,j.external_ticket" VR_RENDER_JOB_PARENT VR_RENDER_CURRENT_PARENT
        " AND j.stage=$4 FOR UPDATE OF j";
    static const char execution_lock_sql[] =
        "SELECT state,COALESCE(fence_token,''),mode,uploaded_asset_id::text,"
        " COALESCE(lease_until>clock_timestamp(),false),"
        " COALESCE(output_json=$3::jsonb,false)"
        " FROM render_executions WHERE id=$1::uuid AND worker_id=$2::uuid"
        " AND runtime_engine='rust-v2' AND job_id=$4::uuid AND task_id=$5::uuid AND workflow_id=$6::uuid FOR UPDATE";
    static const char raw_asset_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid"
        " AND storage_key=$2 AND kind::text='video_raw')";
    static const char storage_object_sql[] =
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')"
        " ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST("
        " storage_objects.retain_until,now()+interval '2 days')"
        " WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=$2"
        " AND storage_objects.size_bytes=$3::bigint";
    static const char storage_ref_sql[] =
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'workflow',$2::uuid,'video_final') ON CONFLICT DO NOTHING";
    static const char final_asset_sql[] =
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        " SELECT gen_random_uuid(),$1::uuid,'video_final'::asset_kind,$2,$3,$4::bigint"
        " WHERE NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid"
        " AND kind::text='video_final' AND storage_key=$2)";
    static const char execution_complete_sql[] =
        "UPDATE render_executions SET state='completed',progress=100,output_json=$4::jsonb,"
        " lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND worker_id=$2::uuid AND fence_token=$3"
        " AND runtime_engine='rust-v2' AND state IN ('running','uploading')"
        " AND lease_until>clock_timestamp()";
    vr_json_document *document = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_error error;
    char execution_id[37];
    char state[32];
    char job_id[37];
    char task_id[37];
    char workflow_id[37];
    char mode[64];
    char saved_fence[256];
    char worker_id[37];
    char uploaded_asset_id[37];
    bool uploaded_asset_is_null = false;
    bool is_null = false;
    bool lease_live = false;
    bool output_asset_present = false;
    char output_asset_id[37];
    const char *fence_token = NULL;
    size_t fence_length = 0U;
    const char *output_asset_text = NULL;
    size_t output_asset_length = 0U;
    char *render_spec = NULL;
    size_t render_spec_length = 0U;
    char *stored_output = NULL;
    size_t stored_output_length = 0U;
    char *metrics_json = NULL;
    size_t metrics_json_length = 0U;
    char *receipt_json = NULL;
    size_t receipt_length = 0U;
    char *input_key = NULL;
    size_t input_key_length = 0U;
    vr_receipt_asset asset;
    char size_text[32];
    bool noop = false;
    bool retired = false;
    bool settled = false;
    int status = 422;

    if (response == NULL) return 422;
    *response = NULL;
    if (database == NULL || storage_root == NULL || execution_id_value == NULL ||
        credential_hash == NULL || body == NULL || body_length > VR_WORKER_COMPLETE_BODY_LIMIT ||
        !completion_uuid_normalize(execution_id_value, strlen(execution_id_value),
                                   execution_id) ||
        !vr_json_parse(body, body_length, VR_WORKER_COMPLETE_BODY_LIMIT,
                       &document, &error) || !vr_json_root_is_object(document)) goto done;
    vr_json_value output_value = vr_json_object_get_value(
        document, vr_json_root_value(document), "output");
    if (!vr_json_value_is_object(document, output_value) ||
        !vr_json_value_write(document, output_value,
                             VR_WORKER_COMPLETE_OUTPUT_LIMIT,
                             &metrics_json, &metrics_json_length, &error)) goto done;
    if (!vr_json_object_string(document, "fence_token", &fence_token,
                               &fence_length) ||
        memchr(fence_token, '\0', fence_length) != NULL) goto done;
    if (vr_json_object_has(document, "output_asset_id") &&
        !vr_json_object_is_null(document, "output_asset_id")) {
        if (!vr_json_object_string(document, "output_asset_id", &output_asset_text,
                                   &output_asset_length) ||
            !completion_uuid_normalize(output_asset_text, output_asset_length,
                                       output_asset_id)) goto done;
        output_asset_present = true;
    }
    if (!vr_db_query_params(database, initial_sql, 2,
            (const char *const[]){execution_id, credential_hash}, &result, &error)) {
        status = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U) {
        status = 401;
        goto done;
    }
    if (!completion_cell_copy(result, 0U, 0U, state, sizeof(state), false,
                              &is_null) ||
        !completion_cell_copy(result, 0U, 1U, job_id, sizeof(job_id), false,
                              &is_null) ||
        !completion_cell_copy(result, 0U, 2U, task_id, sizeof(task_id), false,
                              &is_null) ||
        !completion_cell_copy(result, 0U, 3U, workflow_id, sizeof(workflow_id),
                              false, &is_null) ||
        !completion_cell_copy(result, 0U, 4U, mode, sizeof(mode), false,
                              &is_null) ||
        !completion_cell_copy(result, 0U, 5U, saved_fence,
                              sizeof(saved_fence), false, &is_null) ||
        !completion_cell_copy(result, 0U, 6U, uploaded_asset_id,
                              sizeof(uploaded_asset_id), true,
                              &uploaded_asset_is_null) ||
        !completion_copy_cell_alloc(result, 0U, 7U, &render_spec,
                                    &render_spec_length, false) ||
        !completion_copy_cell_alloc(result, 0U, 8U, &stored_output,
                                    &stored_output_length, false) ||
        !completion_cell_copy(result, 0U, 9U, worker_id, sizeof(worker_id),
                              false, &is_null)) {
        status = 500;
        goto done;
    }
    (void)render_spec_length;
    const char *live_value = vr_db_result_value(result, 0U, 10U, NULL);
    if (live_value == NULL) {
        status = 500;
        goto done;
    }
    lease_live = strcmp(live_value, "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(state, "completed") == 0 &&
        !completion_fence_matches(saved_fence, fence_token, fence_length)) {
        status = 409;
        goto done;
    }
    if (strcmp(state, "completed") == 0 && uploaded_asset_is_null &&
        strcmp(mode, "noop") != 0) {
        if (!completion_receipt_retired(database, execution_id, task_id, job_id,
                workflow_id, mode,
                output_asset_present ? output_asset_id : NULL, &retired)) {
            status = 409;
            goto done;
        }
        if (retired) {
            size_t response_length = 0U;
            if (!completion_execution_json(database, execution_id,
                                           response, &response_length)) {
                status = 500;
                goto done;
            }
            status = 200;
            goto done;
        }
    }
    if (output_asset_present &&
        (uploaded_asset_is_null || strcmp(output_asset_id, uploaded_asset_id) != 0)) {
        status = 409;
        goto done;
    }
    noop = strcmp(mode, "noop") == 0;
    vr_render_receipt receipt = {
        execution_id, job_id, task_id, workflow_id, mode,
        uploaded_asset_is_null ? NULL : uploaded_asset_id, render_spec, stored_output
    };
    if (strcmp(state, "completed") == 0) {
        status = vr_render_replay_completed(database, storage_root, &receipt);
        size_t response_length = 0U;
        if (status == 200 && !completion_execution_json(database, execution_id,
                                                       response, &response_length))
            status = 500;
        goto done;
    }
    if ((strcmp(state, "running") != 0 && strcmp(state, "uploading") != 0) ||
        !completion_fence_matches(saved_fence, fence_token, fence_length) || !lease_live) {
        status = 409;
        goto done;
    }
    if ((noop && !completion_spec_input_key(render_spec, &input_key, &input_key_length)) ||
        !vr_artifact_verify_for_settlement(database, storage_root, &receipt, input_key,
                                           true, &asset)) {
        status = 409;
        goto done;
    }
    const char *output_key = asset.key;
    const char *file_sha = asset.sha256;
    if (!completion_receipt_json(database, execution_id,
            noop ? NULL : uploaded_asset_id, output_key, mode,
            &receipt_json, &receipt_length)) {
        status = 500;
        goto done;
    }
    if (noop) {
        (void)snprintf(size_text, sizeof(size_text), "%llu", (unsigned long long)asset.size);
    }
    if (!vr_db_transaction_begin(database, &transaction, &error) ||
        !vr_db_transaction_query(transaction, task_lock_sql, 1,
            (const char *const[]){task_id}, &result, &error)) {
        status = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U) {
        status = 409;
        goto done;
    }
    const char *runtime_owner = vr_db_result_value(result, 0U, 0U, NULL);
    const char *task_status = vr_db_result_value(result, 0U, 1U, NULL);
    if (runtime_owner == NULL || strcmp(runtime_owner, "rust") != 0 ||
        task_status == NULL || strcmp(task_status, "canceled") == 0 || strcmp(task_status, "failed") == 0) {
        status = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    const char *stage = strcmp(mode, "dub_burn_in") == 0 ? "dubbing" : "render";
    if (!vr_db_transaction_query(transaction, workflow_lock_sql, 2,
            (const char *const[]){workflow_id, task_id}, &result, &error)) {
        status = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "running") != 0) {
        status = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, job_lock_sql, 4,
            (const char *const[]){job_id, task_id, workflow_id, stage},
            &result, &error)) {
        status = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "awaiting") != 0 ||
        vr_db_result_is_null(result, 0U, 1U) ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), execution_id) != 0) {
        status = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, execution_lock_sql, 6,
            (const char *const[]){execution_id, worker_id, receipt_json, job_id, task_id, workflow_id},
            &result, &error)) {
        status = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U) {
        status = 401;
        goto done;
    }
    char current_state[32];
    char current_fence[256];
    char current_mode[64];
    char current_asset[37];
    bool current_asset_is_null = false;
    if (!completion_cell_copy(result, 0U, 0U, current_state,
                              sizeof(current_state), false, &is_null) ||
        !completion_cell_copy(result, 0U, 1U, current_fence,
                              sizeof(current_fence), false, &is_null) ||
        !completion_cell_copy(result, 0U, 2U, current_mode,
                              sizeof(current_mode), false, &is_null) ||
        !completion_cell_copy(result, 0U, 3U, current_asset,
                              sizeof(current_asset), true, &current_asset_is_null)) {
        status = 500;
        goto done;
    }
    const char *current_lease = vr_db_result_value(result, 0U, 4U, NULL);
    const char *stored_matches = vr_db_result_value(result, 0U, 5U, NULL);
    bool current_lease_live = current_lease != NULL && strcmp(current_lease, "t") == 0;
    bool current_result_matches = stored_matches != NULL &&
        (strcmp(stored_matches, "t") == 0 || strcmp(stored_matches, "true") == 0);
    if (!vr_receipt_asset_unchanged(storage_root, &asset)) {
        status = 409;
        goto done;
    }
    if (strcmp(current_state, "completed") == 0) {
        if (!completion_fence_matches(current_fence, fence_token, fence_length) ||
            !current_result_matches) {
            status = 409;
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_commit(transaction, &error)) {
            transaction = NULL;
            status = 500;
            goto done;
        }
        transaction = NULL;
        settled = true;
    } else {
        if ((strcmp(current_state, "running") != 0 &&
             strcmp(current_state, "uploading") != 0) ||
            !completion_fence_matches(current_fence, fence_token, fence_length) ||
            !current_lease_live || strcmp(current_mode, mode) != 0 ||
            current_asset_is_null != noop ||
            (!noop && strcmp(current_asset, uploaded_asset_id) != 0)) {
            status = 409;
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
        if (noop) {
            if (!vr_db_transaction_query(transaction, raw_asset_sql, 2,
                    (const char *const[]){task_id, output_key}, &result, &error)) {
                status = 500;
                goto done;
            }
            if (vr_db_result_rows(result) != 1U ||
                (strcmp(vr_db_result_value(result, 0U, 0U, NULL), "t") != 0 &&
                 strcmp(vr_db_result_value(result, 0U, 0U, NULL), "true") != 0)) {
                status = 409;
                goto done;
            }
            vr_db_result_free(result);
            result = NULL;
            if (!completion_tx_command(transaction, storage_object_sql, 3,
                    (const char *const[]){output_key, file_sha, size_text}, true) ||
                !completion_tx_command(transaction, storage_ref_sql, 2,
                    (const char *const[]){output_key, workflow_id}, false) ||
                !completion_tx_command(transaction, final_asset_sql, 4,
                    (const char *const[]){task_id, output_key, file_sha, size_text}, false) ||
                !completion_tx_command(transaction, task_rendered_sql, 1,
                    (const char *const[]){task_id}, false)) {
                status = 500;
                goto done;
            }
        }
        if (!completion_tx_command(transaction, execution_complete_sql, 4,
                (const char *const[]){execution_id, worker_id, fence_token,
                                      receipt_json}, true)) {
            status = 409;
            goto done;
        }
        if (!vr_db_transaction_commit(transaction, &error)) {
            transaction = NULL;
            status = 500;
            goto done;
        }
        transaction = NULL;
        settled = true;
    }
    if (settled) {
        int settle_status = 500;
        if (!completion_settle_external(database, storage_root, &asset, job_id, execution_id,
                receipt_json, receipt_length, &settle_status)) {
            status = settle_status;
            goto done;
        }
        size_t response_length = 0U;
        if (!completion_execution_json(database, execution_id,
                                       response, &response_length)) {
            status = 500;
            goto done;
        }
        status = 200;
    }
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(metrics_json);
    free(render_spec);
    free(stored_output);
    free(receipt_json);
    free(input_key);
    return status;
}
