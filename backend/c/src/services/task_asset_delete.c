#include "videoroll/task_asset_delete.h"

#include "videoroll/storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool uuid_text(const char *value) {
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

static int error_status(const vr_error *error) {
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        default: return 500;
    }
}

static bool query_exists(vr_db_transaction *transaction, const char *sql,
                         int parameter_count, const char *const parameters[],
                         bool *exists, vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    bool okay = false;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, error)) return false;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (vr_db_result_rows(result) == 1U && value != NULL) {
        *exists = strcmp(value, "t") == 0;
        okay = true;
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid asset guard result");
    }
    vr_db_result_free(result);
    return okay;
}

static bool transaction_command(vr_db_transaction *transaction, const char *sql,
                                int parameter_count, const char *const parameters[],
                                vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, error)) return false;
    vr_db_result_free(result);
    return true;
}

int vr_task_asset_delete(vr_db_pool *database, const char *task_id,
                         const char *asset_id, vr_error *error) {
    static const char task_lock_sql[] =
        "SELECT runtime_owner FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char asset_lock_sql[] =
        "SELECT kind::text,storage_key FROM assets WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char protected_sql[] =
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs j WHERE j.task_id=$1::uuid "
        " AND j.state IN ('pending','running','awaiting','unknown')) "
        " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid "
        "   AND w.state IN ('running','paused','unknown')) "
        " OR EXISTS(SELECT 1 FROM vr2_render_executions e WHERE e.task_id=$1::uuid "
        "   AND (e.state IN ('queued','running','uploading','paused') "
        "     OR (e.state='canceled' AND e.lease_until>now()))) "
        " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.task_id=$1::uuid "
        "   AND p.state NOT IN ('published','failed')) "
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents p WHERE p.task_id=$1::uuid "
        "   AND p.state NOT IN ('published','failed')) "
        " OR EXISTS(SELECT 1 FROM publish_jobs p JOIN publish_batches b ON b.id=p.batch_id "
        "   WHERE p.task_id=$1::uuid AND b.task_id=$1::uuid "
        "     AND b.request_json->>'runtime'='rust-mixed-v1' "
        "     AND (p.state::text IN ('draft','submitting','unknown') OR "
        "       (p.state::text='submitted' AND NULLIF(p.external_id,'') IS NULL "
        "         AND NULLIF(p.external_url,'') IS NULL))) "
        " OR EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=$1::uuid "
        "   AND d.status IN ('queued','preparing','synthesizing','aligning','mixing',"
        "                   'rendering','pause_requested','cancel_requested'))";
    static const char execution_ref_sql[] =
        "SELECT EXISTS(SELECT 1 FROM render_executions WHERE uploaded_asset_id=$1::uuid)";
    static const char link_ids_sql[] =
        "SELECT COALESCE(array_agg(locked.id)::text,'{}') FROM ("
        " SELECT id FROM playout_asset_links WHERE asset_id=$1::uuid FOR UPDATE"
        ") AS locked";
    static const char delete_links_sql[] =
        "DELETE FROM playout_asset_links WHERE asset_id=$1::uuid";
    static const char delete_subtitles_sql[] =
        "DELETE FROM subtitles WHERE task_id=$1::uuid AND storage_key=$2";
    static const char delete_asset_sql[] =
        "DELETE FROM assets WHERE id=$1::uuid AND task_id=$2::uuid";
    static const char other_asset_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1)";
    static const char delete_refs_sql[] =
        "DELETE FROM storage_object_refs WHERE storage_key=$1 AND ("
        " (owner_type='task' AND owner_id=$2::uuid AND role='video_final') "
        " OR (owner_type='workflow' AND owner_id IN ("
        "   SELECT id FROM pipeline_runs WHERE task_id=$2::uuid AND engine='rust-v2')) "
        " OR (owner_type='playout' AND owner_id=ANY($3::uuid[])))";
    static const char expire_object_sql[] =
        "UPDATE storage_objects SET retain_until=now(),updated_at=now() "
        "WHERE storage_key=$1 AND state='live'";

    const char *const task_parameter[] = {task_id};
    const char *const asset_parameters[] = {asset_id, task_id};
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char *storage_key = NULL;
    char *playout_link_ids = NULL;
    int status = 500;
    bool protected = false;
    bool execution_references_asset = false;
    bool another_asset_owns_key = false;
    size_t key_length = 0U;

    vr_error_clear(error);
    if (database == NULL || !uuid_text(task_id) || !uuid_text(asset_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "task and asset must be UUIDs");
        return 400;
    }
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, task_lock_sql, 1,
                                 task_parameter, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_is_null(result, 0U, 0U) ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "rust") != 0) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "asset not found");
        status = 404;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;

    if (!vr_db_transaction_query(transaction, asset_lock_sql, 2,
                                 asset_parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "asset not found");
        status = 404;
        goto done;
    }
    const char *kind = vr_db_result_value(result, 0U, 0U, NULL);
    const char *key = vr_db_result_value(result, 0U, 1U, &key_length);
    if (kind == NULL || key == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "asset storage identity is unavailable");
        goto done;
    }
    if (strcmp(kind, "video_final") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "only video_final assets can be deleted");
        status = 400;
        goto done;
    }
    if (!vr_storage_key_valid(key, key_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        status = 400;
        goto done;
    }
    if (key_length < 3U || memcmp(key, "v2/", 3U) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "legacy physical files are outside the native deletion lifecycle");
        status = 409;
        goto done;
    }
    storage_key = malloc(key_length + 1U);
    if (storage_key == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy asset storage key");
        goto done;
    }
    memcpy(storage_key, key, key_length);
    storage_key[key_length] = '\0';
    vr_db_result_free(result);
    result = NULL;

    if (!query_exists(transaction, protected_sql, 1, task_parameter,
                      &protected, error)) goto done;
    if (protected) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "unfinished workflow or uncertain platform operation still needs this asset");
        status = 409;
        goto done;
    }
    if (!query_exists(transaction, execution_ref_sql, 1,
                      (const char *const[]){asset_id},
                      &execution_references_asset, error)) goto done;
    if (execution_references_asset) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render execution still references this asset");
        status = 409;
        goto done;
    }
    if (!vr_db_transaction_query(transaction, link_ids_sql, 1,
                                 (const char *const[]){asset_id}, &result, error)) goto done;
    const char *array_value = vr_db_result_value(result, 0U, 0U, NULL);
    if (vr_db_result_rows(result) != 1U || array_value == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "database did not return the linked playout identities");
        goto done;
    }
    const size_t link_ids_length = strlen(array_value);
    playout_link_ids = malloc(link_ids_length + 1U);
    if (playout_link_ids == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy linked playout identities");
        goto done;
    }
    memcpy(playout_link_ids, array_value, link_ids_length + 1U);
    vr_db_result_free(result);
    result = NULL;

    if (!transaction_command(transaction, delete_links_sql, 1,
                             (const char *const[]){asset_id}, error) ||
        !transaction_command(transaction, delete_subtitles_sql, 2,
                             (const char *const[]){task_id, storage_key}, error) ||
        !transaction_command(transaction, delete_asset_sql, 2,
                             asset_parameters, error) ||
        !query_exists(transaction, other_asset_sql, 1,
                      (const char *const[]){storage_key},
                      &another_asset_owns_key, error)) goto done;
    if (!another_asset_owns_key &&
        (!transaction_command(transaction, delete_refs_sql, 3,
                              (const char *const[]){storage_key, task_id,
                                                    playout_link_ids}, error) ||
         !transaction_command(transaction, expire_object_sql, 1,
                              (const char *const[]){storage_key}, error))) goto done;

    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    status = 200;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    free(playout_link_ids);
    free(storage_key);
    if (status == 500 && error != NULL && error->code != VR_ERROR_NONE)
        status = error_status(error);
    return status;
}
