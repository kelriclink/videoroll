#include "videoroll/render_management.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_RENDER_JSON_LIMIT (4U * 1024U * 1024U)

static bool result_json(const vr_db_result *result, bool required,
                        const char *not_found_message,
                        char **json, size_t *json_length, vr_error *error) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (result == NULL || json == NULL || json_length == NULL ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) == 0U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        if (!required && result != NULL && vr_db_result_rows(result) == 0U) {
            vr_error_set(error, VR_ERROR_NOT_FOUND, "%s",
                         not_found_message == NULL
                             ? "render resource not found"
                             : not_found_message);
        } else {
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "render management query returned no JSON result");
        }
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > VR_RENDER_JSON_LIMIT) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render management response exceeds its byte limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy render management response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool run_json(vr_db_pool *database, const char *sql, int parameter_count,
                     const char *const parameters[], bool required,
                     const char *not_found_message,
                     char **json, size_t *json_length, vr_error *error) {
    vr_db_result *result = NULL;
    bool succeeded;
    if (!vr_db_query_params(database, sql, parameter_count, parameters,
                            &result, error)) {
        return false;
    }
    succeeded = result_json(result, required, not_found_message,
                            json, json_length, error);
    vr_db_result_free(result);
    return succeeded;
}

static bool valid_query(vr_db_pool *database, char **json,
                        size_t *json_length, vr_error *error) {
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render management query arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    return true;
}

static const char worker_read_query[] =
        "WITH chosen AS ("
        " SELECT w.*,"
        " CASE WHEN w.runtime_engine='rust-v2' THEN ("
        "  SELECT count(*)::int FROM render_executions e"
        "  WHERE e.worker_id=w.id AND e.runtime_engine='rust-v2'"
        "  AND e.state IN ('running','uploading','canceled','paused')"
        "  AND e.lease_until>now()"
        " ) ELSE w.active_jobs END AS live_active_jobs,"
        " GREATEST(floor(extract(epoch FROM (now()-w.last_seen_at))),0)::bigint"
        " AS seconds_since_heartbeat"
        " FROM render_workers w WHERE w.runtime_engine=$1"
        " AND ($2::uuid IS NULL OR w.id=$2::uuid)"
        "), presented AS ("
        " SELECT c.*,COALESCE(devices.value,'[]'::jsonb) AS devices"
        " FROM chosen c"
        " LEFT JOIN LATERAL ("
        "  SELECT jsonb_agg(item.value || jsonb_build_object("
        "    'enabled',NOT flags.disabled,"
        "    'status',CASE WHEN flags.disabled THEN to_jsonb('disabled'::text)"
        "      WHEN item.value ? 'status' THEN item.value->'status'"
        "      ELSE to_jsonb('idle'::text) END) ORDER BY item.ordinality) AS value"
        "  FROM jsonb_array_elements(CASE"
        "    WHEN jsonb_typeof(c.resources->'devices')='array' THEN c.resources->'devices'"
        "    ELSE '[]'::jsonb END) WITH ORDINALITY AS item(value,ordinality)"
        "  CROSS JOIN LATERAL (SELECT COALESCE((item.value ? 'id'"
        "    AND jsonb_typeof(c.labels->'disabled_render_device_ids')='array'"
        "    AND c.labels->'disabled_render_device_ids' @>"
        "        jsonb_build_array(item.value->'id')),false) AS disabled) flags"
        "  WHERE jsonb_typeof(item.value)='object'"
        " ) devices ON true"
        "), payloads AS ("
        " SELECT last_seen_at,jsonb_build_object("
        "  'id',id,'worker_key',worker_key,'name',name,'platform',platform,"
        "  'architecture',architecture,'version',version,'protocol_version',protocol_version,"
        "  'render_spec_versions',render_spec_versions,'capabilities',capabilities,"
        "  'resources',(CASE WHEN jsonb_typeof(resources)='object'"
        "       THEN resources ELSE '{}'::jsonb END) || jsonb_build_object('devices',devices),"
        "  'labels',labels,'status',status,'enabled',enabled,'draining',draining,"
        "  'max_concurrency',max_concurrency,'active_jobs',live_active_jobs,"
        "  'device_count',jsonb_array_length(devices),"
        "  'detected_capacity',jsonb_array_length(devices),"
        "  'effective_capacity',max_concurrency,"
        "  'available_slots',GREATEST(max_concurrency-live_active_jobs,0),"
        "  'last_seen_at',last_seen_at,"
        "  'stale',seconds_since_heartbeat>CASE WHEN $1='rust-v2' THEN 300 ELSE 180 END,"
        "  'seconds_since_heartbeat',seconds_since_heartbeat,"
        "  'credential_active',credential_hash IS NOT NULL AND credential_hash<>''"
        "      AND credential_revoked_at IS NULL"
        " ) || CASE WHEN $1='rust-v2' THEN jsonb_build_object("
        "      'runtime_engine','rust-v2','device_control_supported',false)"
        "      ELSE '{}'::jsonb END AS payload"
        " FROM presented"
        ")"
        " SELECT COALESCE(jsonb_agg(payload ORDER BY last_seen_at DESC),"
        " '[]'::jsonb)::text FROM payloads WHERE $2::uuid IS NULL"
        " HAVING $2::uuid IS NULL"
        " UNION ALL SELECT payload::text FROM payloads WHERE $2::uuid IS NOT NULL";

static bool worker_read_json(vr_db_pool *database, const char *worker_id,
                             bool native, char **json, size_t *json_length,
                             vr_error *error) {
    const char *parameters[2];
    if (!valid_query(database, json, json_length, error)) return false;
    parameters[0] = native ? "rust-v2" : "python";
    parameters[1] = worker_id;
    return run_json(database, worker_read_query, 2, parameters,
                    worker_id == NULL, "render worker not found",
                    json, json_length, error);
}

bool vr_render_management_workers_json(vr_db_pool *database, bool native,
                                       char **json, size_t *json_length,
                                       vr_error *error) {
    return worker_read_json(database, NULL, native, json, json_length, error);
}

bool vr_render_management_worker_update_json(
    vr_db_pool *database, const char *worker_id, bool native,
    bool writes_enabled, const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error) {
    static const char update_query[] =
        "UPDATE render_workers AS target_worker SET"
        " enabled=COALESCE($1::boolean,target_worker.enabled),"
        " draining=COALESCE($2::boolean,target_worker.draining),"
        " max_concurrency=COALESCE($3::integer,target_worker.max_concurrency),"
        " worker_key=COALESCE($4::text,target_worker.worker_key),updated_at=now()"
        " WHERE target_worker.id=$5::uuid AND target_worker.runtime_engine=$6::text"
        " AND ($4::text IS NULL OR NOT EXISTS(SELECT 1 FROM render_workers other"
        "  WHERE other.worker_key=$4::text AND other.id<>target_worker.id))"
        " RETURNING target_worker.id::text";
    static const char duplicate_query[] =
        "SELECT (EXISTS(SELECT 1 FROM render_workers w"
        " WHERE w.id=$1::uuid AND w.runtime_engine=$2::text)"
        " AND $3::text IS NOT NULL AND EXISTS(SELECT 1 FROM render_workers other"
        " WHERE other.worker_key=$3::text AND other.id<>$1::uuid))::text";
    vr_json_document *document = NULL;
    bool enabled_changed = false;
    bool draining_changed = false;
    bool concurrency_changed = false;
    bool worker_key_changed = false;
    bool enabled = false;
    bool draining = false;
    int64_t max_concurrency = 0;
    const char *worker_key_view = NULL;
    size_t worker_key_view_length = 0U;
    size_t worker_key_start = 0U;
    size_t worker_key_length = 0U;
    char *worker_key = NULL;
    char max_concurrency_text[32];
    const char *parameters[6];
    const char *duplicate_parameters[3];
    vr_db_result *result = NULL;
    vr_db_result *duplicate = NULL;
    bool succeeded = false;
    if (!valid_query(database, json, json_length, error)) return false;
    vr_error_clear(error);
    if (worker_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render worker ID");
        return false;
    }
    if (request_body == NULL || request_body_length == 0U ||
        !vr_json_parse(request_body, request_body_length,
                       2U * 1024U * 1024U, &document, error)) {
        if (error == NULL || error->code != VR_ERROR_OUT_OF_MEMORY) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "invalid render worker JSON body");
        }
        return false;
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "render worker patch body must be an object");
        return false;
    }
    if (vr_json_object_has(document, "enabled") &&
        !vr_json_object_is_null(document, "enabled")) {
        if (!vr_json_object_bool(document, "enabled", &enabled)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "render worker enabled must be a boolean or null");
            return false;
        }
        enabled_changed = true;
    }
    if (vr_json_object_has(document, "draining") &&
        !vr_json_object_is_null(document, "draining")) {
        if (!vr_json_object_bool(document, "draining", &draining)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "render worker draining must be a boolean or null");
            return false;
        }
        draining_changed = true;
    }
    if (vr_json_object_has(document, "max_concurrency") &&
        !vr_json_object_is_null(document, "max_concurrency")) {
        if (!vr_json_object_i64(document, "max_concurrency", &max_concurrency) ||
            max_concurrency < INT32_MIN || max_concurrency > INT32_MAX) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "render worker max_concurrency must be an i32 or null");
            return false;
        }
        concurrency_changed = true;
    }
    if (vr_json_object_has(document, "worker_key") &&
        !vr_json_object_is_null(document, "worker_key")) {
        if (!vr_json_object_string(document, "worker_key", &worker_key_view,
                                   &worker_key_view_length) ||
            !vr_management_trim_unicode_space(worker_key_view,
                worker_key_view_length, &worker_key_start, &worker_key_length)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "render worker worker_key must be a string or null");
            return false;
        }
        worker_key_changed = true;
    }
    if (!writes_enabled) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        return false;
    }
    if (concurrency_changed && (max_concurrency < 1 || max_concurrency > 32)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "max_concurrency must be between 1 and 32");
        return false;
    }
    if (worker_key_changed && (worker_key_length == 0U || worker_key_length > 128U)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "worker_key must be 1..128 characters");
        return false;
    }
    if (worker_key_changed &&
        memchr(worker_key_view + worker_key_start, '\0', worker_key_length) != NULL) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render worker key contains a NUL byte");
        return false;
    }
    if (worker_key_changed) {
        worker_key = malloc(worker_key_length + 1U);
        if (worker_key == NULL) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy render worker key");
            return false;
        }
        memcpy(worker_key, worker_key_view + worker_key_start, worker_key_length);
        worker_key[worker_key_length] = '\0';
    }
    vr_json_document_free(document);
    document = NULL;

    if (concurrency_changed &&
        snprintf(max_concurrency_text, sizeof(max_concurrency_text), "%lld",
                 (long long)max_concurrency) < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to format render worker concurrency");
        goto done;
    }
    parameters[0] = enabled_changed ? (enabled ? "true" : "false") : NULL;
    parameters[1] = draining_changed ? (draining ? "true" : "false") : NULL;
    parameters[2] = concurrency_changed ? max_concurrency_text : NULL;
    parameters[3] = worker_key_changed ? worker_key : NULL;
    parameters[4] = worker_id;
    parameters[5] = native ? "rust-v2" : "python";
    if (!vr_db_query_params(database, update_query, 6, parameters, &result, error)) {
        goto done;
    }
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        result = NULL;
        duplicate_parameters[0] = worker_id;
        duplicate_parameters[1] = native ? "rust-v2" : "python";
        duplicate_parameters[2] = worker_key_changed ? worker_key : NULL;
        if (!vr_db_query_params(database, duplicate_query, 3, duplicate_parameters,
                                &duplicate, error)) goto done;
        if (vr_db_result_rows(duplicate) == 1U &&
            !vr_db_result_is_null(duplicate, 0U, 0U)) {
            size_t value_length = 0U;
            const char *conflict = vr_db_result_value(duplicate, 0U, 0U,
                                                       &value_length);
            if (conflict != NULL && value_length == 4U &&
                memcmp(conflict, "true", 4U) == 0) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "render worker key is already in use");
                goto done;
            }
        }
        vr_error_set(error, VR_ERROR_NOT_FOUND, "render worker not found");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    succeeded = worker_read_json(database, worker_id, native,
                                 json, json_length, error);
done:
    if (document != NULL) vr_json_document_free(document);
    vr_db_result_free(result);
    vr_db_result_free(duplicate);
    if (worker_key != NULL) {
        vr_crypto_clear(worker_key, worker_key_length);
        free(worker_key);
    }
    return succeeded;
}

bool vr_render_management_worker_revoke_json(
    vr_db_pool *database, const char *worker_id, bool native,
    bool writes_enabled, char **json, size_t *json_length, vr_error *error) {
    static const char query[] =
        "UPDATE render_workers SET credential_hash=NULL,"
        " credential_revoked_at=now(),status='offline',enabled=FALSE,updated_at=now()"
        " WHERE id=$1::uuid AND runtime_engine=$2::text"
        " RETURNING jsonb_build_object('id',id)::text";
    const char *parameters[2];
    char *ignored = NULL;
    size_t ignored_length = 0U;
    if (!valid_query(database, json, json_length, error)) return false;
    vr_error_clear(error);
    if (worker_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render worker ID");
        return false;
    }
    if (!writes_enabled) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        return false;
    }
    parameters[0] = worker_id;
    parameters[1] = native ? "rust-v2" : "python";
    if (!run_json(database, query, 2, parameters, false, "render worker not found",
                  &ignored, &ignored_length, error)) return false;
    free(ignored);
    return worker_read_json(database, worker_id, native, json, json_length, error);
}

typedef struct {
    const char *value;
    size_t length;
} vr_device_label;

static int compare_device_labels(const void *left, const void *right) {
    const vr_device_label *left_label = left;
    const vr_device_label *right_label = right;
    const size_t common_length = left_label->length < right_label->length
        ? left_label->length : right_label->length;
    const int compared = memcmp(left_label->value, right_label->value,
                                common_length);
    if (compared != 0) return compared;
    if (left_label->length < right_label->length) return -1;
    if (left_label->length > right_label->length) return 1;
    return 0;
}

static bool device_is_advertised(const vr_json_document *document,
                                 vr_json_value array, const char *device_id,
                                 size_t device_id_length) {
    size_t count;
    size_t index;
    if (!vr_json_value_is_array(document, array)) return false;
    count = vr_json_value_size(document, array);
    for (index = 0U; index < count; ++index) {
        vr_json_value item = vr_json_array_get_value(document, array, index);
        vr_json_value item_id;
        const char *text = NULL;
        size_t text_length = 0U;
        if (!vr_json_value_is_object(document, item)) continue;
        item_id = vr_json_object_get_value(document, item, "id");
        if (vr_json_value_is_string(document, item_id, &text, &text_length) &&
            text_length == device_id_length &&
            memcmp(text, device_id, device_id_length) == 0) return true;
    }
    return false;
}

static bool update_disabled_device_labels(vr_json_document *document,
                                          const char *device_id,
                                          size_t device_id_length,
                                          bool enabled, vr_error *error) {
    vr_json_value root = vr_json_root_value(document);
    vr_json_value existing = vr_json_object_get_value(
        document, root, "disabled_render_device_ids");
    size_t existing_count = vr_json_value_is_array(document, existing)
        ? vr_json_value_size(document, existing) : 0U;
    size_t capacity = existing_count + (enabled ? 0U : 1U);
    vr_device_label *items = NULL;
    const char **values = NULL;
    size_t *lengths = NULL;
    size_t count = 0U;
    size_t index;
    size_t unique_count = 0U;
    bool succeeded = false;
    if (capacity > SIZE_MAX / sizeof(*items) ||
        capacity > SIZE_MAX / sizeof(*values) ||
        capacity > SIZE_MAX / sizeof(*lengths)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "disabled render device list is too large");
        return false;
    }
    if (capacity != 0U) {
        items = malloc(capacity * sizeof(*items));
        if (items == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to allocate disabled render device list");
            goto done;
        }
    }
    for (index = 0U; index < existing_count; ++index) {
        vr_json_value item = vr_json_array_get_value(document, existing, index);
        const char *text = NULL;
        size_t text_length = 0U;
        if (!vr_json_value_is_string(document, item, &text, &text_length)) continue;
        if (enabled && text_length == device_id_length &&
            memcmp(text, device_id, device_id_length) == 0) continue;
        items[count].value = text;
        items[count].length = text_length;
        ++count;
    }
    if (!enabled) {
        items[count].value = device_id;
        items[count].length = device_id_length;
        ++count;
    }
    if (count > 1U) {
        qsort(items, count, sizeof(*items), compare_device_labels);
    }
    for (index = 0U; index < count; ++index) {
        if (unique_count != 0U &&
            compare_device_labels(&items[unique_count - 1U], &items[index]) == 0) {
            continue;
        }
        items[unique_count++] = items[index];
    }
    if (unique_count != 0U) {
        values = malloc(unique_count * sizeof(*values));
        lengths = malloc(unique_count * sizeof(*lengths));
        if (values == NULL || lengths == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to serialize disabled render device list");
            goto done;
        }
        for (index = 0U; index < unique_count; ++index) {
            values[index] = items[index].value;
            lengths[index] = items[index].length;
        }
    }
    succeeded = vr_json_object_set_string_array(
        document, "disabled_render_device_ids", values, lengths,
        unique_count, error);
done:
    free(items);
    free(values);
    free(lengths);
    return succeeded;
}

bool vr_render_management_device_update_json(
    vr_db_pool *database, const char *worker_id,
    const char *device_id, size_t device_id_length, bool native,
    bool writes_enabled, const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error) {
    static const char worker_query[] =
        "SELECT resources::text,capabilities::text,labels::text"
        " FROM render_workers WHERE id=$1::uuid AND runtime_engine=$2::text"
        " FOR UPDATE";
    static const char update_query[] =
        "UPDATE render_workers SET labels=$1::jsonb,updated_at=now()"
        " WHERE id=$2::uuid AND runtime_engine=$3::text";
    const char *parameters[3];
    const char *update_parameters[3];
    vr_db_transaction *transaction = NULL;
    vr_db_result *row = NULL;
    vr_db_result *updated = NULL;
    vr_json_document *resources = NULL;
    vr_json_document *capabilities = NULL;
    vr_json_document *labels = NULL;
    char *labels_json = NULL;
    size_t labels_json_length = 0U;
    const char *resources_text;
    const char *capabilities_text;
    const char *labels_text;
    size_t resources_length = 0U;
    size_t capabilities_length = 0U;
    size_t labels_length = 0U;
    bool enabled = false;
    vr_json_value devices;
    bool known = false;
    bool succeeded = false;
    if (!valid_query(database, json, json_length, error)) return false;
    vr_error_clear(error);
    if (worker_id == NULL || device_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render device path");
        return false;
    }
    if (request_body == NULL || request_body_length == 0U ||
        !vr_json_parse(request_body, request_body_length,
                       2U * 1024U * 1024U, &labels, error)) {
        if (error == NULL || error->code != VR_ERROR_OUT_OF_MEMORY) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "invalid render device JSON body");
        }
        return false;
    }
    if (!vr_json_root_is_object(labels) ||
        !vr_json_object_bool(labels, "enabled", &enabled)) {
        vr_json_document_free(labels);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "render device enabled must be a boolean");
        return false;
    }
    if (!writes_enabled) {
        vr_json_document_free(labels);
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        return false;
    }
    if (native) {
        vr_json_document_free(labels);
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "native render device scheduling is not yet supported; drain the entire worker instead");
        return false;
    }
    if (device_id_length == 0U || device_id_length > 256U ||
        memchr(device_id, '\0', device_id_length) != NULL) {
        vr_json_document_free(labels);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "render device ID is invalid");
        return false;
    }
    vr_json_document_free(labels);
    labels = NULL;
    parameters[0] = worker_id;
    parameters[1] = native ? "rust-v2" : "python";
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!vr_db_transaction_query(transaction, worker_query, 2, parameters,
                                 &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "render worker not found");
        goto done;
    }
    resources_text = vr_db_result_value(row, 0U, 0U, &resources_length);
    capabilities_text = vr_db_result_value(row, 0U, 1U, &capabilities_length);
    labels_text = vr_db_result_value(row, 0U, 2U, &labels_length);
    if (resources_text == NULL || capabilities_text == NULL || labels_text == NULL ||
        resources_length > VR_RENDER_JSON_LIMIT ||
        capabilities_length > VR_RENDER_JSON_LIMIT ||
        labels_length > VR_RENDER_JSON_LIMIT) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render worker JSON state exceeds its byte limit");
        goto done;
    }
    if (!vr_json_parse(resources_text, resources_length, VR_RENDER_JSON_LIMIT,
                       &resources, error) ||
        !vr_json_parse(capabilities_text, capabilities_length, VR_RENDER_JSON_LIMIT,
                       &capabilities, error)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to parse render worker resource state");
        goto done;
    }
    devices = vr_json_object_get_value(resources,
                vr_json_root_value(resources), "devices");
    if (!vr_json_value_is_array(resources, devices)) {
        devices = vr_json_object_get_value(capabilities,
                    vr_json_root_value(capabilities), "devices");
        known = device_is_advertised(capabilities, devices,
                                     device_id, device_id_length);
    } else {
        known = device_is_advertised(resources, devices,
                                     device_id, device_id_length);
    }
    if (!known) {
        vr_error_set(error, VR_ERROR_NOT_FOUND,
                     "render device not found on worker");
        goto done;
    }
    if (!vr_json_parse(labels_text, labels_length, VR_RENDER_JSON_LIMIT,
                       &labels, error)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to parse render worker label state");
        goto done;
    }
    if (!vr_json_root_is_object(labels)) {
        static const char empty_object[] = "{}";
        vr_json_document_free(labels);
        labels = NULL;
        if (!vr_json_parse(empty_object, sizeof(empty_object) - 1U,
                           VR_RENDER_JSON_LIMIT, &labels, error)) goto done;
    }
    if (!update_disabled_device_labels(labels, device_id, device_id_length,
                                       enabled, error) ||
        !vr_json_write(labels, &labels_json, &labels_json_length, error)) goto done;
    (void)labels_json_length;
    update_parameters[0] = labels_json;
    update_parameters[1] = worker_id;
    update_parameters[2] = native ? "rust-v2" : "python";
    if (!vr_db_transaction_query(transaction, update_query, 3,
                                 update_parameters, &updated, error)) goto done;
    vr_db_result_free(updated);
    updated = NULL;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = worker_read_json(database, worker_id, native,
                                 json, json_length, error);
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(row);
    vr_db_result_free(updated);
    vr_json_document_free(resources);
    vr_json_document_free(capabilities);
    vr_json_document_free(labels);
    free(labels_json);
    return succeeded;
}

bool vr_render_management_enrollments_json(vr_db_pool *database, bool native,
                                           char **json, size_t *json_length,
                                           vr_error *error) {
    static const char query[] =
        "SELECT COALESCE(jsonb_agg(payload ORDER BY created_at DESC),"
        " '[]'::jsonb)::text FROM ("
        " SELECT jsonb_build_object('id',id,'label',label,'status',status,"
        " 'expires_at',expires_at,'consumed_at',consumed_at,'worker_id',worker_id,"
        " 'created_at',created_at) AS payload,created_at"
        " FROM render_worker_enrollments WHERE runtime_engine=$1"
        " ORDER BY created_at DESC LIMIT 100"
        ") enrollments";
    const char *parameters[1];
    if (!valid_query(database, json, json_length, error)) return false;
    parameters[0] = native ? "rust-v2" : "python";
    return run_json(database, query, 1, parameters, true,
                    NULL,
                    json, json_length, error);
}

static void bytes_to_hex(const unsigned char *bytes, size_t byte_count,
                         char *output) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    for (index = 0U; index < byte_count; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[byte_count * 2U] = '\0';
}

static bool random_uuid_text(char output[37], vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t input_index;
    size_t output_index = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "secure random generation failed");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (input_index = 0U; input_index < sizeof(bytes); ++input_index) {
        if (input_index == 4U || input_index == 6U || input_index == 8U ||
            input_index == 10U) {
            output[output_index++] = '-';
        }
        output[output_index++] = digits[bytes[input_index] >> 4U];
        output[output_index++] = digits[bytes[input_index] & 0x0fU];
    }
    output[output_index] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool enrollment_token(bool native, char token[69], char hash[65],
                             vr_error *error) {
    unsigned char random[32];
    unsigned char digest[32];
    const size_t prefix_length = native ? 0U : 4U;
    bool succeeded = false;
    if (!vr_crypto_random_bytes(random, sizeof(random))) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "secure random generation failed");
        goto done;
    }
    /* Rust joins two UUID v4 values without dashes for the enrollment token. */
    random[6] = (unsigned char)((random[6] & 0x0fU) | 0x40U);
    random[8] = (unsigned char)((random[8] & 0x3fU) | 0x80U);
    random[22] = (unsigned char)((random[22] & 0x0fU) | 0x40U);
    random[24] = (unsigned char)((random[24] & 0x3fU) | 0x80U);
    if (!native) memcpy(token, "vre_", 4U);
    bytes_to_hex(random, sizeof(random), token + prefix_length);
    if (!vr_crypto_sha256((const unsigned char *)token,
                          prefix_length + 64U, digest)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to hash render enrollment token");
        goto done;
    }
    bytes_to_hex(digest, sizeof(digest), hash);
    succeeded = true;
done:
    vr_crypto_clear(random, sizeof(random));
    vr_crypto_clear(digest, sizeof(digest));
    return succeeded;
}

bool vr_render_management_enrollment_create_json(
    vr_db_pool *database, const char *request_body, size_t request_body_length,
    bool native, bool writes_enabled, const char *request_origin,
    char **json, size_t *json_length, vr_error *error) {
    static const char insert_query[] =
        "INSERT INTO render_worker_enrollments"
        " (id,token_hash,label,status,expires_at,runtime_engine)"
        " VALUES ($1::uuid,$2::text,$3::text,'active',"
        " now()+($4::bigint*interval '1 minute'),$5::text)"
        " RETURNING jsonb_build_object('id',id,'expires_at',expires_at)::text";
    static const char response_query[] =
        "SELECT ($1::jsonb || jsonb_build_object('token',$2::text,"
        " 'server_url',$3::text))::text";
    vr_json_document *document = NULL;
    const char *label_view = "";
    size_t label_length = 0U;
    char *label = NULL;
    char *insert_json = NULL;
    char *server_url = NULL;
    size_t insert_json_length = 0U;
    size_t server_url_length = 0U;
    int64_t ttl = 30;
    char id[37];
    char token[69] = {0};
    char hash[65] = {0};
    char ttl_text[32];
    const char *insert_parameters[5];
    const char *response_parameters[3];
    bool succeeded = false;
    if (!valid_query(database, json, json_length, error)) return false;
    vr_error_clear(error);
    if (request_origin == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "request render server URL must not be NULL");
        return false;
    }
    if (request_body == NULL || request_body_length == 0U ||
        !vr_json_parse(request_body, request_body_length,
                       2U * 1024U * 1024U, &document, error)) {
        if (error == NULL || error->code != VR_ERROR_OUT_OF_MEMORY) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "invalid render enrollment JSON body");
        }
        return false;
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "render enrollment body must be an object");
        return false;
    }
    if (vr_json_object_has(document, "label") &&
        !vr_json_object_is_null(document, "label") &&
        !vr_json_object_string(document, "label", &label_view, &label_length)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "render enrollment label must be a string or null");
        return false;
    }
    if (vr_json_object_has(document, "ttl_minutes") &&
        !vr_json_object_is_null(document, "ttl_minutes") &&
        !vr_json_object_i64(document, "ttl_minutes", &ttl)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "render enrollment ttl_minutes must be an integer or null");
        return false;
    }
    if (!writes_enabled) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        return false;
    }
    if (label_length > 128U || ttl < 5 || ttl > 1440) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "label must be <=128 bytes, ttl_minutes 5..1440");
        return false;
    }
    if (memchr(label_view, '\0', label_length) != NULL) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render enrollment label contains a NUL byte");
        return false;
    }
    label = malloc(label_length + 1U);
    if (label == NULL) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy render enrollment label");
        return false;
    }
    memcpy(label, label_view, label_length);
    label[label_length] = '\0';
    vr_json_document_free(document);
    document = NULL;

    if (!random_uuid_text(id, error) ||
        !enrollment_token(native, token, hash, error)) goto done;
    if (snprintf(ttl_text, sizeof(ttl_text), "%lld", (long long)ttl) < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to format render enrollment lifetime");
        goto done;
    }
    insert_parameters[0] = id;
    insert_parameters[1] = hash;
    insert_parameters[2] = label;
    insert_parameters[3] = ttl_text;
    insert_parameters[4] = native ? "rust-v2" : "python";
    if (!run_json(database, insert_query, 5, insert_parameters, true, NULL,
                  &insert_json, &insert_json_length, error)) goto done;
    if (!vr_management_render_server_url(database, request_origin,
                                         &server_url, &server_url_length, error)) {
        goto done;
    }
    (void)insert_json_length;
    (void)server_url_length;
    response_parameters[0] = insert_json;
    response_parameters[1] = token;
    response_parameters[2] = server_url;
    succeeded = run_json(database, response_query, 3, response_parameters,
                         true, NULL, json, json_length, error);
done:
    if (document != NULL) vr_json_document_free(document);
    if (label != NULL) {
        vr_crypto_clear(label, label_length);
        free(label);
    }
    free(insert_json);
    free(server_url);
    vr_crypto_clear(token, sizeof(token));
    vr_crypto_clear(hash, sizeof(hash));
    return succeeded;
}

bool vr_render_management_enrollment_revoke_json(
    vr_db_pool *database, const char *enrollment_id, bool native,
    bool writes_enabled, char **json, size_t *json_length, vr_error *error) {
    static const char query[] =
        "UPDATE render_worker_enrollments SET status=CASE WHEN status='active'"
        " THEN 'revoked' ELSE status END WHERE id=$1::uuid AND runtime_engine=$2"
        " RETURNING jsonb_build_object('id',id,'label',label,'status',status,"
        " 'expires_at',expires_at,'consumed_at',consumed_at,'worker_id',worker_id,"
        " 'created_at',created_at)::text";
    const char *parameters[2];
    if (!valid_query(database, json, json_length, error)) return false;
    if (enrollment_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render worker enrollment ID");
        return false;
    }
    if (!writes_enabled) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        return false;
    }
    parameters[0] = enrollment_id;
    parameters[1] = native ? "rust-v2" : "python";
    return run_json(database, query, 2, parameters, false,
                    "render worker enrollment not found",
                    json, json_length, error);
}

static const char execution_select[] =
    "SELECT e.id,COALESCE(e.render_job_id,e.job_id) AS render_job_id,"
    " e.worker_id,e.attempt,"
    " CASE WHEN e.runtime_engine='rust-v2' AND e.state='completed'"
    " THEN 'succeeded' ELSE e.state END AS state,"
    " e.transfer_mode,e.progress,e.lease_until,e.render_spec,"
    " e.metrics,e.log_tail,e.error_message,"
    " CASE WHEN e.runtime_engine='rust-v2' AND e.state IN ('running','uploading')"
    " THEN e.updated_at ELSE e.heartbeat_at END AS heartbeat_at,"
    " e.started_at,e.finished_at,e.created_at,e.runtime_engine,"
    " w.name AS worker_name,COALESCE(j.task_id,e.task_id) AS task_id,"
    " COALESCE(j.status::text,o.status) AS job_status,"
    " COALESCE(e.runtime_engine='rust-v2' AND e.uploaded_asset_id IS NULL"
    "   AND e.state IN ('queued','running','uploading')"
    "   AND o.status='awaiting' AND ((o.stage='render' AND e.mode<>'dub_burn_in')"
    "       OR (o.stage='dubbing' AND e.mode='dub_burn_in'))"
    "   AND o.external_ticket=e.id::text AND o.task_id=e.task_id"
    "   AND o.workflow_id=e.workflow_id AND f.engine='rust-v2'"
    "   AND f.task_id=e.task_id AND f.state='running' AND f.current_stage=o.stage"
    "   AND t.runtime_owner='rust'"
    "   AND t.status::text NOT IN ('canceled','failed','published','publishing')"
    "   AND NOT EXISTS(SELECT 1 FROM operation_inbox other"
    "       WHERE other.workflow_id=e.workflow_id"
    "       AND other.runtime_engine='rust-v2' AND other.id<>e.job_id"
    "       AND other.status IN ('pending','running','awaiting','unknown')),false)"
    "   AS native_control_safe,"
    " COALESCE(e.state='queued' OR (e.state IN ('running','uploading')"
    "       AND e.lease_until<=now()),false) AS native_requeue_safe,"
    " COALESCE(e.runtime_engine='python' AND e.state IN ('failed','canceled','lost')"
    "   AND (e.lease_until IS NULL OR e.lease_until<=now())"
    "   AND j.status::text IN ('failed','canceled')"
    "   AND j.lease_owner IS NULL AND j.lease_until IS NULL"
    "   AND d.status IN ('failed','paused') AND d.lease_owner IS NULL"
    "   AND d.lease_until IS NULL"
    "   AND j.operation_key='youdub:p2-render:'||d.id::text"
    "   AND d.output_json->>'render_job_id'=j.id::text"
    "   AND d.output_json->'youdub'->>'stage'='rendering_p2'"
    "   AND t.runtime_owner='rust'"
    "   AND t.status::text NOT IN ('canceled','publishing') AND h.id IS NULL,false)"
    "   AS historical_p2_candidate,h.status AS historical_recovery_status"
    " FROM render_executions e"
    " LEFT JOIN render_workers w ON w.id=e.worker_id"
    " LEFT JOIN render_jobs j ON j.id=e.render_job_id"
    " LEFT JOIN operation_inbox o ON o.id=e.job_id AND o.runtime_engine='rust-v2'"
    " LEFT JOIN pipeline_runs f ON f.id=e.workflow_id"
    " LEFT JOIN tasks t ON t.id=COALESCE(e.task_id,j.task_id)"
    " LEFT JOIN dubbing_jobs d ON d.id::text=j.request_json->>'dubbing_job_id'"
    "       AND d.task_id=j.task_id"
    " LEFT JOIN operation_inbox h"
    "       ON h.operation_key='rust-historical-p2-render:'||j.id::text"
    "       AND h.runtime_engine='rust-historical-p2-render'";

#define VR_EXEC_PAYLOAD "jsonb_build_object(" \
    "'id',r.id,'render_job_id',r.render_job_id,'worker_id',r.worker_id," \
    "'attempt',r.attempt,'state',r.state,'transfer_mode',r.transfer_mode," \
    "'progress',r.progress,'lease_until',r.lease_until,'render_spec',r.render_spec," \
    "'worker_name',r.worker_name,'task_id',r.task_id,'job_status',r.job_status," \
    "'metrics',r.metrics,'log_tail',r.log_tail,'error_message',r.error_message," \
    "'heartbeat_at',r.heartbeat_at,'started_at',r.started_at,'finished_at',r.finished_at)"

static const char executions_query[] =
    "SELECT COALESCE(jsonb_agg(" VR_EXEC_PAYLOAD
    " || CASE WHEN $5::boolean THEN jsonb_build_object("
    " 'runtime_engine',r.runtime_engine,"
    " 'control_supported',r.native_control_safe OR ("
    "    (r.native_control_safe AND r.native_requeue_safe AND r.attempt<5)"
    "    OR ($6::boolean AND r.historical_p2_candidate)),"
    " 'cancel_supported',r.native_control_safe,"
    " 'requeue_supported',(r.native_control_safe AND r.native_requeue_safe"
    "       AND r.attempt<5) OR ($6::boolean AND r.historical_p2_candidate))"
    " || CASE WHEN $6::boolean THEN"
    "       jsonb_build_object('historical_recovery_status',r.historical_recovery_status)"
    "       ELSE '{}'::jsonb END"
    " ELSE '{}'::jsonb END ORDER BY r.created_at DESC),"
    " '[]'::jsonb)::text FROM ("
    " SELECT * FROM (" /* execution_select is appended at runtime below */
    ") selected WHERE (runtime_engine='python' OR ($5::boolean AND runtime_engine='rust-v2'))"
    " AND ($1::uuid IS NULL OR worker_id=$1::uuid)"
    " AND ($2::uuid IS NULL OR task_id=$2::uuid)"
    " AND ($3::text IS NULL OR state=$3::text)"
    " ORDER BY created_at DESC LIMIT $4::bigint) r";

static const char execution_detail_query[] =
    "SELECT (" VR_EXEC_PAYLOAD
    " || CASE WHEN $5::boolean THEN jsonb_build_object("
    " 'runtime_engine',r.runtime_engine,"
    " 'control_supported',r.native_control_safe OR ("
    "    (r.native_control_safe AND r.native_requeue_safe AND r.attempt<5)"
    "    OR ($6::boolean AND r.historical_p2_candidate)),"
    " 'cancel_supported',r.native_control_safe,"
    " 'requeue_supported',(r.native_control_safe AND r.native_requeue_safe"
    "       AND r.attempt<5) OR ($6::boolean AND r.historical_p2_candidate))"
    " || CASE WHEN $6::boolean THEN"
    "       jsonb_build_object('historical_recovery_status',r.historical_recovery_status)"
    "       ELSE '{}'::jsonb END"
    " ELSE '{}'::jsonb END)::text FROM ("
    " SELECT * FROM (" /* execution_select is appended at runtime below */
    ") selected WHERE id=$1::uuid AND $2::uuid IS NULL"
    " AND $3::text IS NULL AND $4::bigint IS NULL"
    " AND (runtime_engine='python' OR ($5::boolean AND runtime_engine='rust-v2'))"
    ") r";

static bool execution_query(vr_db_pool *database, const char *filter_sql,
                            const char *const parameters[], int count,
                            bool required, char **json, size_t *json_length,
                            vr_error *error) {
    size_t select_length = strlen(execution_select);
    size_t filter_length = strlen(filter_sql);
    char *query;
    bool succeeded;
    size_t prefix_length;
    size_t suffix_offset;
    const char *marker = " SELECT * FROM (";
    const char *marker_position = strstr(filter_sql, marker);
    if (marker_position == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "invalid render execution query template");
        return false;
    }
    prefix_length = (size_t)(marker_position - filter_sql) + strlen(marker);
    suffix_offset = prefix_length;
    if (select_length > SIZE_MAX - filter_length - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "render execution query is too large");
        return false;
    }
    query = malloc(filter_length + select_length + 1U);
    if (query == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate render execution query");
        return false;
    }
    memcpy(query, filter_sql, prefix_length);
    memcpy(query + prefix_length, execution_select, select_length);
    memcpy(query + prefix_length + select_length,
           filter_sql + suffix_offset, filter_length - suffix_offset);
    query[filter_length + select_length] = '\0';
    succeeded = run_json(database, query, count, parameters, required,
                         "render execution not found",
                         json, json_length, error);
    free(query);
    return succeeded;
}

bool vr_render_management_executions_json(vr_db_pool *database,
                                          const char *worker_id,
                                          const char *task_id,
                                          const char *state,
                                          int64_t limit, bool native,
                                          bool historical_p2,
                                          char **json, size_t *json_length,
                                          vr_error *error) {
    const char *parameters[6];
    char limit_text[32];
    if (!valid_query(database, json, json_length, error)) return false;
    if (limit < 1 || limit > 500) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "render execution limit must be between 1 and 500");
        return false;
    }
    (void)snprintf(limit_text, sizeof(limit_text), "%lld", (long long)limit);
    parameters[0] = worker_id;
    parameters[1] = task_id;
    parameters[2] = state;
    parameters[3] = limit_text;
    parameters[4] = native ? "true" : "false";
    parameters[5] = historical_p2 ? "true" : "false";
    return execution_query(database, executions_query, parameters, 6, true,
                           json, json_length, error);
}

bool vr_render_management_execution_json(vr_db_pool *database,
                                         const char *execution_id,
                                         bool native, bool historical_p2,
                                         char **json, size_t *json_length,
                                         vr_error *error) {
    const char *parameters[6];
    if (!valid_query(database, json, json_length, error)) return false;
    if (execution_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render execution id");
        return false;
    }
    parameters[0] = execution_id;
    parameters[1] = NULL;
    parameters[2] = NULL;
    parameters[3] = NULL;
    parameters[4] = native ? "true" : "false";
    parameters[5] = historical_p2 ? "true" : "false";
    return execution_query(database, execution_detail_query, parameters, 6, false,
                           json, json_length, error);
}
