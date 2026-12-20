#include "videoroll/render_management.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
    " 'control_supported',r.native_control_safe,"
    " 'cancel_supported',r.native_control_safe,"
    " 'requeue_supported',(r.native_control_safe AND r.native_requeue_safe"
    "       AND r.attempt<5))"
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
    " 'control_supported',r.native_control_safe,"
    " 'cancel_supported',r.native_control_safe,"
    " 'requeue_supported',(r.native_control_safe AND r.native_requeue_safe"
    "       AND r.attempt<5))"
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

static bool execution_tx_query(vr_db_transaction *transaction, const char *sql,
                               int parameter_count,
                               const char *const parameters[],
                               vr_db_result **result, vr_error *error) {
    return vr_db_transaction_query(transaction, sql, parameter_count,
                                   parameters, result, error);
}

static bool execution_tx_command(vr_db_transaction *transaction,
                                 const char *sql, int parameter_count,
                                 const char *const parameters[],
                                 bool require_one, vr_error *error) {
    vr_db_result *result = NULL;
    unsigned long affected = 0UL;
    bool succeeded = false;
    if (!execution_tx_query(transaction, sql, parameter_count, parameters,
                            &result, error)) return false;
    if (!vr_db_result_affected_rows(result, &affected)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render execution update did not return an affected-row count");
        goto done;
    }
    if (require_one && affected != 1UL) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render execution changed while applying the action");
        goto done;
    }
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool execution_cell_copy(const vr_db_result *result, size_t row,
                                size_t column, char *output,
                                size_t output_capacity, bool nullable,
                                bool *is_null, vr_error *error) {
    const char *value;
    size_t length = 0U;
    if (result == NULL || output == NULL || output_capacity == 0U ||
        is_null == NULL || row >= vr_db_result_rows(result) ||
        column >= vr_db_result_columns(result)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "invalid render execution database result");
        return false;
    }
    *is_null = vr_db_result_is_null(result, row, column);
    if (*is_null) {
        if (!nullable) {
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "render execution database result is missing a required value");
            return false;
        }
        output[0] = '\0';
        return true;
    }
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length >= output_capacity) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "render execution database value exceeds its expected size");
        return false;
    }
    memcpy(output, value, length);
    output[length] = '\0';
    return true;
}

static bool execution_uuid_text_valid(const char *value) {
    size_t index;
    if (value == NULL || strlen(value) != 36U) return false;
    for (index = 0U; index < 36U; ++index) {
        unsigned char byte = (unsigned char)value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != (unsigned char)'-') return false;
        } else if (!((byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
                     (byte >= (unsigned char)'a' && byte <= (unsigned char)'f') ||
                     (byte >= (unsigned char)'A' && byte <= (unsigned char)'F'))) {
            return false;
        }
    }
    return true;
}

static bool execution_uuid_text_canonicalize(char value[37]) {
    size_t index;
    if (!execution_uuid_text_valid(value)) return false;
    for (index = 0U; index < 36U; ++index) {
        if (value[index] >= 'A' && value[index] <= 'F') {
            value[index] = (char)(value[index] + ('a' - 'A'));
        }
    }
    return true;
}

static bool execution_tx_single_bool(vr_db_transaction *transaction,
                                     const char *sql, int parameter_count,
                                     const char *const parameters[],
                                     bool *value, vr_error *error) {
    vr_db_result *result = NULL;
    char text[16];
    bool is_null = false;
    bool succeeded = false;
    if (value == NULL ||
        !execution_tx_query(transaction, sql, parameter_count, parameters,
                            &result, error)) return false;
    if (vr_db_result_rows(result) != 1U ||
        !execution_cell_copy(result, 0U, 0U, text, sizeof(text), false,
                             &is_null, error)) goto done;
    if (strcmp(text, "true") == 0 || strcmp(text, "t") == 0) {
        *value = true;
    } else if (strcmp(text, "false") == 0 || strcmp(text, "f") == 0) {
        *value = false;
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "invalid boolean render execution result");
        goto done;
    }
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool execution_tx_commit_read(vr_db_transaction **transaction,
                                     vr_db_pool *database,
                                     const char *execution_id, bool native,
                                     bool historical_p2, char **json,
                                     size_t *json_length, vr_error *error) {
    if (transaction == NULL || *transaction == NULL ||
        !vr_db_transaction_commit(*transaction, error)) {
        if (transaction != NULL) *transaction = NULL;
        return false;
    }
    *transaction = NULL;
    return vr_render_management_execution_json(database, execution_id, native,
                                               historical_p2, json,
                                               json_length, error);
}

static bool p2_failure_record(vr_db_transaction *transaction,
                              const char *task_id, const char *dubbing_id,
                              const char *render_job_id,
                              const char *execution_id, const char *message,
                              vr_error *error) {
    static const char old_events_query[] =
        "SELECT id::text,status,attempt_count,lease_owner,lease_until,"
        "delivered_at,task_name FROM outbox_events WHERE operation_key=$1 FOR UPDATE";
    static const char inbox_insert[] =
        "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,"
        "task_id,request_json,result_json,completed_at)"
        " VALUES($1::uuid,$2,'rust-render-events','completed',$3::uuid,"
        " jsonb_build_object('dubbing_job_id',$4::uuid,'render_job_id',$5::uuid,"
        " 'execution_id',$6::uuid),jsonb_build_object('status','failed','error',$7::text),now())"
        " ON CONFLICT(operation_key) DO NOTHING";
    static const char ownership_query[] =
        "SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key=$1"
        " AND runtime_engine='rust-render-events' AND status='completed'"
        " AND task_id=$2::uuid AND request_json->>'execution_id'=$3::text)::text";
    static const char settle_outbox[] =
        "UPDATE outbox_events SET status='native_completed',"
        " task_name='rust.render.dubbing_failed',delivered_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND status='pending'";
    char operation_key[160];
    char operation_id[37];
    const char *parameters[7];
    vr_db_result *old_events = NULL;
    bool owned = false;
    bool succeeded = false;
    size_t row;
    if (snprintf(operation_key, sizeof(operation_key),
                 "workflow-dubbing-finished:%s:failed", dubbing_id) < 0 ||
        !random_uuid_text(operation_id, error)) return false;
    parameters[0] = operation_key;
    if (!execution_tx_query(transaction, old_events_query, 1, parameters,
                            &old_events, error)) return false;
    for (row = 0U; row < vr_db_result_rows(old_events); ++row) {
        char status[48];
        char task_name[128];
        char attempts_text[32];
        bool is_null = false;
        bool prior_native_completion;
        bool untouched_pending;
        if (!execution_cell_copy(old_events, row, 1U, status, sizeof(status),
                                 false, &is_null, error) ||
            !execution_cell_copy(old_events, row, 2U, attempts_text,
                                 sizeof(attempts_text), false, &is_null, error) ||
            !execution_cell_copy(old_events, row, 6U, task_name,
                                 sizeof(task_name), false, &is_null, error)) {
            goto done;
        }
        prior_native_completion = strcmp(status, "native_completed") == 0 &&
            strcmp(task_name, "rust.render.dubbing_failed") == 0;
        untouched_pending = strcmp(status, "pending") == 0 &&
            strcmp(attempts_text, "0") == 0 &&
            vr_db_result_is_null(old_events, row, 3U) &&
            vr_db_result_is_null(old_events, row, 4U) &&
            vr_db_result_is_null(old_events, row, 5U) &&
            strcmp(task_name, "subtitle_service.push_dubbing_workflow_event") == 0;
        if (!prior_native_completion && !untouched_pending) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "legacy dubbing event may already have been delivered");
            goto done;
        }
    }

    parameters[0] = operation_id;
    parameters[1] = operation_key;
    parameters[2] = task_id;
    parameters[3] = dubbing_id;
    parameters[4] = render_job_id;
    parameters[5] = execution_id;
    parameters[6] = message;
    if (!execution_tx_command(transaction, inbox_insert, 7, parameters,
                              false, error)) goto done;
    parameters[0] = operation_key;
    parameters[1] = task_id;
    parameters[2] = execution_id;
    if (!execution_tx_single_bool(transaction, ownership_query, 3,
                                  parameters, &owned, error)) goto done;
    if (!owned) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "historical dubbing notification belongs to another runtime");
        goto done;
    }
    for (row = 0U; row < vr_db_result_rows(old_events); ++row) {
        char status[48];
        char event_id[37];
        bool is_null = false;
        if (!execution_cell_copy(old_events, row, 0U, event_id,
                                 sizeof(event_id), false, &is_null, error) ||
            !execution_cell_copy(old_events, row, 1U, status,
                                 sizeof(status), false, &is_null, error)) {
            succeeded = false;
            goto done;
        }
        if (strcmp(status, "pending") != 0) continue;
        parameters[0] = event_id;
        if (!execution_tx_command(transaction, settle_outbox, 1, parameters,
                                  true, error)) {
            goto done;
        }
    }
    succeeded = true;
done:
    vr_db_result_free(old_events);
    return succeeded;
}

static bool native_execution_action(vr_db_pool *database,
                                    const char *execution_id,
                                    const char *reason, bool requeue,
                                    bool historical_p2, char **json,
                                    size_t *json_length, vr_error *error) {
    static const char peek_query[] =
        "SELECT task_id::text,workflow_id::text,job_id::text,runtime_engine"
        " FROM render_executions WHERE id=$1::uuid";
    static const char task_lock[] =
        "SELECT runtime_owner,status::text FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock[] =
        "SELECT state,current_stage FROM pipeline_runs"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND engine='rust-v2' FOR UPDATE";
    static const char job_lock[] =
        "SELECT status,external_ticket,stage FROM operation_inbox"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND workflow_id=$3::uuid"
        " AND stage IN ('render','dubbing') AND runtime_engine='rust-v2' FOR UPDATE";
    static const char execution_lock[] =
        "SELECT state,attempt,uploaded_asset_id::text,mode,"
        " COALESCE(lease_until<=now(),false)::text FROM render_executions"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND workflow_id=$3::uuid"
        " AND job_id=$4::uuid AND runtime_engine='rust-v2' FOR UPDATE";
    static const char other_active_query[] =
        "SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE workflow_id=$1::uuid"
        " AND runtime_engine='rust-v2' AND id<>$2::uuid"
        " AND status IN ('pending','running','awaiting','unknown'))::text";
    static const char requeue_update[] =
        "UPDATE render_executions SET state='queued',worker_id=NULL,"
        " fence_token=NULL,lease_until=NULL,progress=0,finished_at=NULL,"
        " error_message=$2,updated_at=now() WHERE id=$1::uuid";
    static const char cancel_execution_update[] =
        "UPDATE render_executions SET state='canceled',lease_until=CASE"
        " WHEN state IN ('running','uploading') AND lease_until>now()"
        " THEN lease_until ELSE NULL END,finished_at=now(),error_message=$2,"
        " updated_at=now() WHERE id=$1::uuid";
    static const char cancel_job_update[] =
        "UPDATE operation_inbox SET status='canceled',lease_token=NULL,"
        " lease_until=NULL,last_error=$2,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND runtime_engine='rust-v2'";
    static const char cancel_workflow_update[] =
        "UPDATE pipeline_runs SET state='canceled',error_message=$2,updated_at=now()"
        " WHERE id=$1::uuid AND engine='rust-v2'";
    static const char cancel_task_update[] =
        "UPDATE tasks SET status='canceled'::task_status,updated_at=now()"
        " WHERE id=$1::uuid";
    static const char event_insert[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,$4,"
        " jsonb_build_object('execution_id',$5::uuid,'reason',$6::text))";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[6];
    char task_id[37];
    char workflow_id[37];
    char job_id[37];
    char engine[32];
    char runtime_owner[64];
    char task_status[48];
    char workflow_state[48];
    char current_stage[48];
    char job_state[48];
    char external_ticket[64];
    char job_stage[48];
    char execution_state[48];
    char attempt_text[32];
    char uploaded_asset[64];
    char mode[48];
    char expired_text[16];
    char event_id[37];
    char expected_stage[48];
    bool is_null = false;
    bool other_active = false;
    long attempt;
    char *attempt_end = NULL;
    bool succeeded = false;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    parameters[0] = execution_id;
    if (!execution_tx_query(transaction, peek_query, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "render execution not found");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 3U, engine, sizeof(engine),
                             false, &is_null, error)) goto done;
    if (strcmp(engine, "python") == 0) {
        const char *detail = "historical render executions are read-only";
        if (requeue) {
            detail = historical_p2
                ? "historical P2 recovery worker is not migrated to C"
                : "historical P2 recovery requires native-only management after legacy drain";
        }
        vr_error_set(error, VR_ERROR_CONFLICT, "%s", detail);
        goto done;
    }
    if (strcmp(engine, "rust-v2") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "historical render executions are read-only");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, task_id, sizeof(task_id),
                             false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, workflow_id,
                             sizeof(workflow_id), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 2U, job_id, sizeof(job_id),
                             false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = task_id;
    if (!execution_tx_query(transaction, task_lock, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) == 0U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render task identity mismatch");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, runtime_owner,
                             sizeof(runtime_owner), true, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, task_status,
                             sizeof(task_status), false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = workflow_id;
    parameters[1] = task_id;
    if (!execution_tx_query(transaction, workflow_lock, 2, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render workflow identity mismatch");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, workflow_state,
                             sizeof(workflow_state), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, current_stage,
                             sizeof(current_stage), true, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = job_id;
    parameters[1] = task_id;
    parameters[2] = workflow_id;
    if (!execution_tx_query(transaction, job_lock, 3, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "render job identity mismatch");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, job_state,
                             sizeof(job_state), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, external_ticket,
                             sizeof(external_ticket), true, &is_null, error) ||
        !execution_cell_copy(result, 0U, 2U, job_stage,
                             sizeof(job_stage), false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = execution_id;
    parameters[1] = task_id;
    parameters[2] = workflow_id;
    parameters[3] = job_id;
    if (!execution_tx_query(transaction, execution_lock, 4, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render execution identity mismatch");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, execution_state,
                             sizeof(execution_state), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, attempt_text,
                             sizeof(attempt_text), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 2U, uploaded_asset,
                             sizeof(uploaded_asset), true, &is_null, error) ||
        !execution_cell_copy(result, 0U, 3U, mode, sizeof(mode), false,
                             &is_null, error) ||
        !execution_cell_copy(result, 0U, 4U, expired_text,
                             sizeof(expired_text), false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    expected_stage[0] = '\0';
    (void)snprintf(expected_stage, sizeof(expected_stage), "%s",
                  strcmp(mode, "dub_burn_in") == 0 ? "dubbing" : "render");
    if (strcmp(job_stage, expected_stage) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "render mode/stage mismatch");
        goto done;
    }
    if (strcmp(runtime_owner, "rust") != 0 ||
        strcmp(external_ticket, execution_id) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render ownership or ticket mismatch");
        goto done;
    }
    if (!requeue && strcmp(execution_state, "canceled") == 0 &&
        strcmp(workflow_state, "canceled") == 0 &&
        strcmp(job_state, "canceled") == 0) {
        succeeded = execution_tx_commit_read(&transaction, database,
            execution_id, true, historical_p2, json, json_length, error);
        goto done;
    }
    attempt = strtol(attempt_text, &attempt_end, 10);
    if (attempt_end == attempt_text || *attempt_end != '\0') {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "invalid render execution attempt number");
        goto done;
    }
    if ((strcmp(execution_state, "queued") != 0 &&
         strcmp(execution_state, "running") != 0 &&
         strcmp(execution_state, "uploading") != 0) ||
        uploaded_asset[0] != '\0' || strcmp(workflow_state, "running") != 0 ||
        strcmp(current_stage, expected_stage) != 0 ||
        strcmp(job_state, "awaiting") != 0 ||
        strcmp(task_status, "canceled") == 0 ||
        strcmp(task_status, "failed") == 0 ||
        strcmp(task_status, "published") == 0 ||
        strcmp(task_status, "publishing") == 0 ||
        (requeue && strcmp(execution_state, "queued") != 0 &&
         strcmp(expired_text, "true") != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render control requires an eligible execution without uploaded output in a running render stage");
        goto done;
    }
    parameters[0] = workflow_id;
    parameters[1] = job_id;
    if (!execution_tx_single_bool(transaction, other_active_query, 2,
                                  parameters, &other_active, error)) goto done;
    if (other_active) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "another workflow stage is active or uncertain");
        goto done;
    }
    if (requeue) {
        if (attempt >= 5L) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "render retry budget exhausted; restart the task workflow");
            goto done;
        }
        if (strcmp(execution_state, "queued") == 0) {
            succeeded = execution_tx_commit_read(&transaction, database,
                execution_id, true, historical_p2, json, json_length, error);
            goto done;
        }
        parameters[0] = execution_id;
        parameters[1] = reason;
        if (!execution_tx_command(transaction, requeue_update, 2,
                                  parameters, true, error)) goto done;
    } else {
        parameters[0] = execution_id;
        parameters[1] = reason;
        if (!execution_tx_command(transaction, cancel_execution_update, 2,
                                  parameters, true, error)) goto done;
        parameters[0] = job_id;
        parameters[1] = reason;
        if (!execution_tx_command(transaction, cancel_job_update, 2,
                                  parameters, true, error)) goto done;
        parameters[0] = workflow_id;
        parameters[1] = reason;
        if (!execution_tx_command(transaction, cancel_workflow_update, 2,
                                  parameters, true, error)) goto done;
        parameters[0] = task_id;
        if (!execution_tx_command(transaction, cancel_task_update, 1,
                                  parameters, true, error)) goto done;
    }
    if (!random_uuid_text(event_id, error)) goto done;
    parameters[0] = event_id;
    parameters[1] = workflow_id;
    parameters[2] = job_id;
    parameters[3] = requeue ? "render.admin_requeued" : "workflow.canceled";
    parameters[4] = execution_id;
    parameters[5] = reason;
    if (!execution_tx_command(transaction, event_insert, 6, parameters,
                              true, error)) goto done;
    succeeded = execution_tx_commit_read(&transaction, database,
        execution_id, true, historical_p2, json, json_length, error);
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return succeeded;
}

static bool python_execution_action(vr_db_pool *database,
                                    const char *execution_id,
                                    const char *reason, bool requeue,
                                    bool native, bool historical_p2,
                                    char **json, size_t *json_length,
                                    vr_error *error) {
    static const char task_id_query[] =
        "SELECT j.task_id::text FROM render_executions e"
        " JOIN render_jobs j ON j.id=e.render_job_id"
        " WHERE e.id=$1::uuid AND e.runtime_engine='python'";
    static const char task_lock[] =
        "SELECT COALESCE(runtime_owner,'') FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char execution_lock[] =
        "SELECT state,render_job_id::text,worker_id::text"
        " FROM render_executions WHERE id=$1::uuid AND runtime_engine='python' FOR UPDATE";
    static const char job_lock[] =
        "SELECT status,CASE WHEN jsonb_typeof(request_json->'dubbing_job_id')='string'"
        " THEN CASE WHEN length(request_json->>'dubbing_job_id')<=36"
        " THEN request_json->>'dubbing_job_id' ELSE 'invalid' END ELSE NULL END,"
        " COALESCE(lease_owner,''),task_id::text"
        " FROM render_jobs WHERE id=$1::uuid FOR UPDATE";
    static const char dubbing_lock[] =
        "SELECT id::text,task_id::text,status,output_json->>'render_job_id'"
        " FROM dubbing_jobs WHERE id=$1::uuid FOR UPDATE";
    static const char dubbing_requeue_update[] =
        "UPDATE dubbing_jobs SET status='rendering',error_message=NULL,"
        " output_json=jsonb_set(CASE WHEN jsonb_typeof(output_json)='object'"
        " THEN output_json ELSE '{}'::jsonb END,'{youdub}',"
        " (CASE WHEN jsonb_typeof(output_json->'youdub')='object'"
        " THEN output_json->'youdub' ELSE '{}'::jsonb END)||"
        " jsonb_build_object('stage','rendering_p2'),true),updated_at=now()"
        " WHERE id=$1::uuid";
    static const char execution_requeue_update[] =
        "UPDATE render_executions SET state='canceled',"
        " finished_at=COALESCE(finished_at,now()),error_message=$1,updated_at=now()"
        " WHERE id=$2::uuid AND state IN ('claimed','running','uploading')";
    static const char job_requeue_update[] =
        "UPDATE render_jobs SET status='queued',progress=0,started_at=NULL,"
        " finished_at=NULL,error_message=$1,retry_count=retry_count+1,"
        " lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),updated_at=now()"
        " WHERE id=$2::uuid";
    static const char execution_cancel_update[] =
        "UPDATE render_executions SET state='canceled',error_message=$1,"
        " finished_at=now(),updated_at=now() WHERE id=$2::uuid";
    static const char job_cancel_update[] =
        "UPDATE render_jobs SET status='canceled',error_message=$1,"
        " finished_at=now(),lease_owner=NULL,lease_until=NULL,heartbeat_at=now(),"
        " updated_at=now() WHERE id=$2::uuid";
    static const char old_flow_query[] =
        "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
        " AND engine<>'rust-v2' AND state NOT IN"
        " ('succeeded','failed','canceled','completed'))::text";
    static const char dubbing_cancel_update[] =
        "UPDATE dubbing_jobs SET status='failed',error_message=left($1,2000),"
        " updated_at=now() WHERE id=$2::uuid";
    static const char worker_decrement[] =
        "UPDATE render_workers SET active_jobs=GREATEST(0,active_jobs-1),"
        " status='online',updated_at=now() WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[4];
    char task_id[37];
    char owner[96];
    char task_owner[64];
    char state_before[48];
    char job_id[37];
    char worker_id[37];
    char job_status[48];
    char lease_owner[128];
    char job_task_id[37];
    char dubbing_id[37];
    char dubbing_task_id[37];
    char dubbing_status[48];
    char dubbing_render_job_id[37];
    char failure_message[1200];
    bool has_dubbing = false;
    bool is_null = false;
    bool old_flow = false;
    bool succeeded = false;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    parameters[0] = execution_id;
    if (!execution_tx_query(transaction, task_id_query, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !execution_cell_copy(result, 0U, 0U, task_id, sizeof(task_id),
                             false, &is_null, error)) {
        if (vr_db_result_rows(result) == 0U) {
            vr_error_set(error, VR_ERROR_NOT_FOUND,
                         "render execution not found");
        }
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = task_id;
    if (!execution_tx_query(transaction, task_lock, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !execution_cell_copy(result, 0U, 0U, task_owner, sizeof(task_owner),
                             false, &is_null, error)) {
        if (vr_db_result_rows(result) == 0U) {
            vr_error_set(error, VR_ERROR_NOT_FOUND, "render task not found");
        }
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = execution_id;
    if (!execution_tx_query(transaction, execution_lock, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "render execution not found");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, state_before,
                             sizeof(state_before), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, job_id, sizeof(job_id), false,
                             &is_null, error) ||
        !execution_cell_copy(result, 0U, 2U, worker_id, sizeof(worker_id),
                             false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = job_id;
    if (!execution_tx_query(transaction, job_lock, 1, parameters,
                            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "render job not found");
        goto done;
    }
    if (!execution_cell_copy(result, 0U, 0U, job_status, sizeof(job_status),
                             false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 1U, dubbing_id,
                             sizeof(dubbing_id), true, &is_null, error) ||
        !execution_cell_copy(result, 0U, 2U, lease_owner,
                             sizeof(lease_owner), false, &is_null, error) ||
        !execution_cell_copy(result, 0U, 3U, job_task_id,
                             sizeof(job_task_id), false, &is_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(task_id, job_task_id) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render job task identity mismatch");
        goto done;
    }
    if (!requeue && strcmp(state_before, "claimed") != 0 &&
        strcmp(state_before, "running") != 0 &&
        strcmp(state_before, "uploading") != 0) {
        succeeded = execution_tx_commit_read(&transaction, database,
            execution_id, native, historical_p2, json, json_length, error);
        goto done;
    }
    has_dubbing = dubbing_id[0] != '\0';
    if (has_dubbing && !execution_uuid_text_canonicalize(dubbing_id)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "invalid P2 dubbing job ID");
        goto done;
    }
    if (snprintf(owner, sizeof(owner), "render-worker:%s", execution_id) < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to format render execution owner");
        goto done;
    }
    if ((requeue || strcmp(state_before, "claimed") == 0 ||
         strcmp(state_before, "running") == 0 ||
         strcmp(state_before, "uploading") == 0) && lease_owner[0] != '\0' &&
        strcmp(lease_owner, owner) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "render job is owned by another execution");
        goto done;
    }
    if (has_dubbing) {
        parameters[0] = dubbing_id;
        if (!execution_tx_query(transaction, dubbing_lock, 1, parameters,
                                &result, error)) goto done;
        if (vr_db_result_rows(result) == 1U) {
            if (!execution_cell_copy(result, 0U, 0U, dubbing_id,
                                     sizeof(dubbing_id), false, &is_null, error) ||
                !execution_cell_copy(result, 0U, 1U, dubbing_task_id,
                                     sizeof(dubbing_task_id), false, &is_null, error) ||
                !execution_cell_copy(result, 0U, 2U, dubbing_status,
                                     sizeof(dubbing_status), false, &is_null, error) ||
                !execution_cell_copy(result, 0U, 3U, dubbing_render_job_id,
                                     sizeof(dubbing_render_job_id), true,
                                     &is_null, error)) goto done;
            has_dubbing = true;
        } else {
            has_dubbing = false;
            if (requeue) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "P2 dubbing state cannot be requeued");
                goto done;
            }
        }
        vr_db_result_free(result);
        result = NULL;
        if (requeue && (strcmp(dubbing_task_id, job_task_id) != 0 ||
                        strcmp(dubbing_status, "canceled") == 0 ||
                        strcmp(dubbing_status, "succeeded") == 0)) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "P2 dubbing state cannot be requeued");
            goto done;
        }
    }
    if (requeue) {
        if (strcmp(task_owner, "rust") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "historical render cannot be requeued by Rust; restart the native render or dubbing stage");
            goto done;
        }
        if (strcmp(state_before, "canceled") == 0 &&
            strcmp(job_status, "queued") == 0) {
            succeeded = execution_tx_commit_read(&transaction, database,
                execution_id, native, historical_p2, json, json_length, error);
            goto done;
        }
        if (has_dubbing &&
            (strcmp(dubbing_status, "paused") == 0 ||
             strcmp(dubbing_status, "failed") == 0)) {
            parameters[0] = dubbing_id;
            if (!execution_tx_command(transaction, dubbing_requeue_update, 1,
                                      parameters, true, error)) goto done;
        }
        parameters[0] = reason;
        parameters[1] = execution_id;
        if (!execution_tx_command(transaction, execution_requeue_update, 2,
                                  parameters, false, error)) goto done;
        parameters[0] = reason;
        parameters[1] = job_id;
        if (!execution_tx_command(transaction, job_requeue_update, 2,
                                  parameters, true, error)) goto done;
    } else {
        parameters[0] = reason;
        parameters[1] = execution_id;
        if (!execution_tx_command(transaction, execution_cancel_update, 2,
                                  parameters, true, error)) goto done;
        if (strcmp(lease_owner, owner) == 0) {
            parameters[0] = reason;
            parameters[1] = job_id;
            if (!execution_tx_command(transaction, job_cancel_update, 2,
                                      parameters, true, error)) goto done;
        }
    }
    if (!requeue && has_dubbing && strcmp(lease_owner, owner) == 0 &&
        strcmp(dubbing_status, "rendering") == 0) {
        if (snprintf(failure_message, sizeof(failure_message),
                     "P2 render canceled: %s", reason) < 0) {
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "unable to format P2 cancellation message");
            goto done;
        }
        if (strcmp(dubbing_task_id, task_id) != 0 ||
            strcmp(dubbing_render_job_id, job_id) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "P2 render does not own dubbing job");
            goto done;
        }
        parameters[0] = task_id;
        if (!execution_tx_single_bool(transaction, old_flow_query, 1,
                                      parameters, &old_flow, error)) goto done;
        if (strcmp(task_owner, "rust") != 0 || old_flow) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "P2 render belongs to historical Python workflow; drain or migrate ownership before Rust cancellation");
            goto done;
        }
        parameters[0] = failure_message;
        parameters[1] = dubbing_id;
        if (!execution_tx_command(transaction, dubbing_cancel_update, 2,
                                  parameters, true, error) ||
            !p2_failure_record(transaction, task_id, dubbing_id, job_id,
                               execution_id, failure_message, error)) goto done;
    }
    if ((strcmp(state_before, "claimed") == 0 ||
                     strcmp(state_before, "running") == 0 ||
                     strcmp(state_before, "uploading") == 0)) {
        parameters[0] = worker_id;
        if (!execution_tx_command(transaction, worker_decrement, 1,
                                  parameters, true, error)) goto done;
    }
    succeeded = execution_tx_commit_read(&transaction, database,
        execution_id, native, historical_p2, json, json_length, error);
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return succeeded;
}

bool vr_render_management_execution_action_json(
    vr_db_pool *database, const char *execution_id, bool requeue,
    bool native, bool historical_p2, bool writes_enabled,
    const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error) {
    static const char default_reason[] = "canceled by coordinator";
    vr_json_document *document = NULL;
    const char *reason_view = default_reason;
    size_t reason_length = sizeof(default_reason) - 1U;
    size_t trim_start = 0U;
    size_t trim_length = 0U;
    char canonical_execution_id[37];
    char *reason = NULL;
    bool succeeded = false;
    if (!valid_query(database, json, json_length, error)) return false;
    if (execution_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render execution id");
        return false;
    }
    if (!execution_uuid_text_valid(execution_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render execution id");
        return false;
    }
    memcpy(canonical_execution_id, execution_id, 36U);
    canonical_execution_id[36] = '\0';
    (void)execution_uuid_text_canonicalize(canonical_execution_id);
    if (request_body == NULL || request_body_length == 0U ||
        !vr_json_parse(request_body, request_body_length,
                       2U * 1024U * 1024U, &document, error)) {
        if (error == NULL || error->code != VR_ERROR_OUT_OF_MEMORY) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "invalid execution action JSON body");
        }
        return false;
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "execution action body must be an object");
        return false;
    }
    if (vr_json_object_has(document, "reason") &&
        !vr_json_object_is_null(document, "reason")) {
        if (!vr_json_object_string(document, "reason", &reason_view,
                                   &reason_length)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "execution action reason must be a string or null");
            return false;
        }
    }
    if (!vr_management_trim_unicode_space(reason_view, reason_length,
                                          &trim_start, &trim_length) ||
        trim_length == 0U || reason_length > 1024U ||
        memchr(reason_view, '\0', reason_length) != NULL) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "reason must be 1..1024 characters");
        return false;
    }
    reason = malloc(reason_length + 1U);
    if (reason == NULL) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy render execution action reason");
        return false;
    }
    memcpy(reason, reason_view, reason_length);
    reason[reason_length] = '\0';
    vr_json_document_free(document);
    document = NULL;
    (void)trim_start;
    if (!writes_enabled) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
        goto done;
    }
    if (native) {
        succeeded = native_execution_action(database, canonical_execution_id, reason,
            requeue, historical_p2, json, json_length, error);
    } else {
        succeeded = python_execution_action(database, canonical_execution_id, reason,
            requeue, native, historical_p2, json, json_length, error);
    }
done:
    if (reason != NULL) {
        vr_crypto_clear(reason, reason_length);
        free(reason);
    }
    return succeeded;
}

/* Explicit wire projection: never serialize the credential hash or internal columns. */
#define WORKER_INFO                                                                                \
    "jsonb_build_object('id',w.id,'worker_key',w.worker_key,'name',w.name,"                        \
    "'platform',w.platform,'architecture',w.architecture,'version',w.version,"                     \
    "'protocol_version',w.protocol_version,'render_spec_versions',w.render_spec_versions,"         \
    "'capabilities',w.capabilities,'resources',w.resources,'labels',w.labels,"                     \
    "'status',w.status,'enabled',w.enabled,'draining',w.draining,'max_concurrency',w.max_"         \
    "concurrency,"                                                                                 \
    "'last_seen_at',w.last_seen_at,'active_jobs',CASE WHEN w.runtime_engine='python' THEN "        \
    "w.active_jobs"                                                                                \
    " ELSE (SELECT count(*) FROM render_executions e WHERE e.worker_id=w.id AND "                  \
    "e.runtime_engine='rust-v2'"                                                                   \
    " AND e.state IN ('running','uploading','paused','canceled') AND e.lease_until>now()) END)"

static const char register_worker[] =
    "WITH locked AS (SELECT id FROM render_worker_enrollments WHERE NOT $6::bool AND "
    "runtime_engine=$2"
    " AND token_hash=$1 AND status='active' AND consumed_at IS NULL AND expires_at>now() FOR "
    "UPDATE),"
    " invitation AS (SELECT id FROM locked UNION ALL SELECT NULL::uuid WHERE $6), "
    " worker AS (INSERT INTO render_workers AS "
    "old(id,worker_key,name,platform,architecture,version,"
    " protocol_version,render_spec_versions,capabilities,resources,labels,max_concurrency,"
    " credential_hash,credential_issued_at,status,runtime_engine)"
    " SELECT gen_random_uuid(),p->>'worker_key',p->>'name',p->>'platform',p->>'architecture',"
    " coalesce(p->>'version',''),coalesce((p->>'protocol_version')::int,1),"
    " coalesce(p->'render_spec_versions','[1]'),coalesce(p->'capabilities','{}'),"
    " coalesce(p->'resources','{}'),CASE WHEN $6 THEN "
    "coalesce(p->'labels','{}')||jsonb_build_object('local',true,'standalone',true)"
    " ELSE coalesce(p->'labels','{}') END,coalesce((p->>'max_concurrency')::int,1),"
    " $4,now(),'online',$2 FROM invitation CROSS JOIN (SELECT $3::jsonb p) input"
    " ON CONFLICT(worker_key) DO UPDATE SET name=excluded.name,platform=excluded.platform,"
    " architecture=excluded.architecture,version=excluded.version,protocol_version=excluded."
    "protocol_version,"
    " render_spec_versions=excluded.render_spec_versions,capabilities=excluded.capabilities,"
    " resources=excluded.resources,labels=CASE WHEN $2='python' AND old.labels ? "
    "'disabled_render_device_ids'"
    " THEN "
    "excluded.labels||jsonb_build_object('disabled_render_device_ids',old.labels->'disabled_render_"
    "device_ids')"
    " ELSE excluded.labels END,max_concurrency=CASE WHEN $2='python' THEN old.max_concurrency ELSE "
    "excluded.max_concurrency END,"
    " enabled=$6 OR old.enabled OR $2='rust-v2',draining=old.draining AND $2='python',"
    " credential_hash=$4,credential_issued_at=now(),credential_revoked_at=NULL,status='online',"
    " last_seen_at=now(),updated_at=now() WHERE old.runtime_engine=$2 RETURNING *),"
    " consumed AS (UPDATE render_worker_enrollments i SET "
    "worker_id=w.id,status='consumed',consumed_at=now()"
    " FROM worker w,invitation a WHERE i.id=a.id RETURNING i.id)"
    " SELECT jsonb_build_object('worker'," WORKER_INFO
    ",'credential',$5::text)::text FROM worker w WHERE $6 OR EXISTS(SELECT FROM consumed)"
    " UNION ALL SELECT 'collision' FROM invitation WHERE NOT EXISTS(SELECT FROM worker)";

static const char node_heartbeat[] =
    "WITH worker AS (UPDATE render_workers w SET status=p->>'status',resources=p->'resources',"
    " capabilities=coalesce(nullif(p->'capabilities','null'),w.capabilities),"
    " draining=w.draining OR ($2='python' AND p->>'status'='draining'),"
    " active_jobs=CASE WHEN $2='python' THEN (SELECT count(*) FROM render_executions e"
    " WHERE e.worker_id=w.id AND e.state IN ('claimed','running','uploading')) ELSE w.active_jobs "
    "END,"
    " last_seen_at=now(),updated_at=now() FROM (SELECT $3::jsonb p) input"
    " WHERE w.id=$4::uuid AND w.runtime_engine=$2 AND w.enabled AND w.credential_hash=$1"
    " AND w.credential_revoked_at IS NULL RETURNING w.*) SELECT " WORKER_INFO
    "::text FROM worker w";

static const char poll_cancel[] =
    "SELECT jsonb_build_object('cancel_requested',stopped OR reason IS NOT "
    "NULL,'reason',reason)::text FROM ("
    " SELECT ($2='rust-v2' AND e.state IN ('paused','canceled')) stopped,CASE"
    " WHEN $2='python' THEN CASE WHEN e.state NOT IN ('claimed','running','uploading') THEN "
    "'execution is '||e.state"
    " WHEN e.lease_until<=now() THEN 'render execution lease expired'"
    " WHEN j.id IS NULL OR j.status='canceled' THEN 'render job canceled'"
    " WHEN t.id IS NULL OR t.status='canceled' OR (t.status='published' AND NOT coalesce("
    " jsonb_typeof(j.request_json->'dubbing_job_id')='string' AND "
    "j.request_json->>'dubbing_job_id'<>'',false))"
    " THEN 'task stopped or terminal' END"
    " WHEN e.state IN ('paused','canceled') THEN e.error_message"
    " WHEN f.id IS NULL OR t.id IS NULL THEN 'render workflow disappeared'"
    " WHEN t.status='canceled' OR f.state<>'running' THEN 'render canceled: "
    "task='||upper(t.status::text)||',workflow='||f.state END reason"
    " FROM render_executions e JOIN render_workers w ON w.id=e.worker_id"
    " LEFT JOIN render_jobs j ON j.id=e.render_job_id LEFT JOIN tasks t ON "
    "t.id=coalesce(j.task_id,e.task_id)"
    " LEFT JOIN pipeline_runs f ON f.id=e.workflow_id AND f.task_id=t.id AND f.engine='rust-v2'"
    " WHERE e.id=$3::uuid AND w.enabled AND w.credential_revoked_at IS NULL AND "
    "w.credential_hash=$1"
    " AND w.runtime_engine=$2 AND e.runtime_engine=$2) decision";

static bool wire_hash(const char *token, char hash[65]) {
    unsigned char digest[32];
    if (!vr_crypto_sha256((const unsigned char *)token, strlen(token), digest))
        return false;
    bytes_to_hex(digest, sizeof(digest), hash);
    return true;
}

static bool wire_label(const char *s, size_t n, bool legacy, size_t limit) {
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c & 192) != 128)
            ++count;
        if (!legacy &&
            (c < 32 || c == 127 || (c == 194 && i + 1 < n && (unsigned char)s[i + 1] < 160)))
            return false;
    }
    return n > 0 && (legacy ? n : count) <= limit;
}

static int validate_enroll(vr_json_document *d, bool legacy, bool local) {
    const char *keys[] = {"worker_key", "name", "platform", "architecture", "version"};
    for (size_t i = 0; i < 5; i++) {
        const char *s;
        size_t n;
        if (i >= 3 && !vr_json_object_has(d, keys[i]))
            continue;
        if (i == 3 && vr_json_object_is_null(d, keys[i]))
            continue;
        if (!vr_json_object_string(d, keys[i], &s, &n))
            return 422;
        if (i < 3 && !wire_label(s, n, legacy, i == 2 ? 32 : 128))
            return 400;
        if (i >= 3 && n > (i == 3 ? 32U : 64U))
            return 400;
    }
    int64_t protocol = 1, slots = 1;
    if ((vr_json_object_has(d, "protocol_version") &&
         !vr_json_object_i64(d, "protocol_version", &protocol)) ||
        (vr_json_object_has(d, "max_concurrency") &&
         !vr_json_object_i64(d, "max_concurrency", &slots)))
        return 422;
    if (protocol < 1 || protocol > (legacy ? 100 : 1) || slots < 1 || slots > 32)
        return 400;
    if (vr_json_object_has(d, "render_spec_versions")) {
        size_t n;
        bool v1 = false;
        if (!vr_json_object_array_size(d, "render_spec_versions", &n))
            return 422;
        vr_json_value a =
            vr_json_object_get_value(d, vr_json_root_value(d), "render_spec_versions");
        for (size_t i = 0; i < n; i++) {
            int64_t v;
            if (!vr_json_value_i64(d, vr_json_array_get_value(d, a, i), &v) || v < INT32_MIN ||
                v > INT32_MAX)
                return 422;
            if (local && (v < 1 || v > 100))
                return 400;
            if (v == 1)
                v1 = true;
        }
        if (legacy ? (!n || n > 16) : !v1)
            return 400;
    }
    return 200;
}

static int report_execution(vr_db_pool *db, const char *id, const char *hash, bool legacy,
                            bool logs, vr_json_document *d, char **response) {
    static const char lock[] =
        "SELECT e.fence_token,e.state,coalesce(e.lease_until>clock_timestamp(),$2='python'),"
        " EXISTS(SELECT FROM render_jobs j WHERE j.id=e.render_job_id AND "
        "j.lease_owner='render-worker:'||e.id::text)"
        " FROM render_executions e JOIN render_workers w ON w.id=e.worker_id"
        " WHERE e.id=$3::uuid AND w.enabled AND w.credential_revoked_at IS NULL AND "
        "w.credential_hash=$1"
        " AND w.runtime_engine=$2 AND e.runtime_engine=$2 FOR UPDATE OF e";
    static const char update[] =
        "UPDATE render_executions SET updated_at=now(),"
        " log_tail=CASE WHEN NOT $3::bool THEN log_tail WHEN $4::bool THEN "
        "right(coalesce(log_tail,'')||($2::jsonb->>'text'),262144)"
        " ELSE right(coalesce(log_tail,'')||chr(10)||($2::jsonb->>'text'),100000) END,"
        " state=CASE WHEN $4 AND NOT $3 THEN 'running' ELSE state END,"
        " heartbeat_at=CASE WHEN $4 AND NOT $3 THEN now() ELSE heartbeat_at END,"
        " lease_until=CASE WHEN $3 THEN lease_until WHEN $4 THEN now()+interval '180 seconds' ELSE "
        "now()+interval '240 seconds' END,"
        " progress=CASE WHEN $3 THEN progress ELSE "
        "coalesce(($2::jsonb->>'progress')::int,progress) END,"
        " metrics=CASE WHEN $3 THEN metrics ELSE coalesce($2::jsonb->'metrics','null'::jsonb) END"
        " WHERE id=$1::uuid RETURNING "
        "jsonb_build_object('id',id,'worker_id',worker_id,'attempt',attempt,"
        " 'render_job_id',coalesce(render_job_id,job_id),'fence_token',fence_token,'state',state,"
        " 'transfer_mode',CASE WHEN $4 THEN transfer_mode ELSE 'http' END,'progress',progress,"
        " 'lease_until',lease_until,'render_spec',render_spec)::text";
    const char *fence, *s;
    size_t n, len, out;
    int64_t progress = 0;
    bool supplied =
        !logs && vr_json_object_has(d, "progress") && !vr_json_object_is_null(d, "progress");
    if (!vr_json_object_string(d, "fence_token", &fence, &n))
        return 422;
    if (legacy && (n < 16 || n > 64))
        return 400;
    if (logs) {
        if (!vr_json_object_string(d, "text", &s, &len))
            return 422;
        size_t chars = 0;
        for (size_t i = 0; i < len; i++)
            if (((unsigned char)s[i] & 192) != 128)
                chars++;
        if ((legacy ? chars : len) > 65536)
            return 400;
    } else {
        if (supplied && !vr_json_object_i64(d, "progress", &progress))
            return 422;
        if (progress < 0 || progress > 100 ||
            (legacy && !vr_json_value_is_object(
                           d, vr_json_object_get_value(d, vr_json_root_value(d), "metrics"))))
            return 400;
        if (vr_json_object_has(d, "stage") && !vr_json_object_is_null(d, "stage")) {
            if (!vr_json_object_string(d, "stage", &s, &len))
                return 422;
            if (len > 64 || (len && !wire_label(s, len, legacy, 64)))
                return 400;
        }
    }
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    vr_error error;
    char *payload = NULL;
    int code = 500;
    const char *params[] = {hash, legacy ? "python" : "rust-v2", id};
    if (!vr_db_transaction_begin(db, &tx, &error) ||
        !vr_db_transaction_query(tx, lock, 3, params, &row, &error))
        goto done;
    if (!vr_db_result_rows(row)) {
        code = 401;
        goto done;
    }
    const char *saved = vr_db_result_value(row, 0, 0, &len);
    const char *state = vr_db_result_value(row, 0, 1, NULL);
    if (!saved || !n || n != len ||
        !vr_crypto_constant_time_equal((const unsigned char *)saved, (const unsigned char *)fence,
                                       n) ||
        (strcmp(state, "running") && strcmp(state, "uploading") &&
         (!legacy || strcmp(state, "claimed"))) ||
        (!(legacy && logs) && strcmp(vr_db_result_value(row, 0, 2, NULL), "t")) ||
        (legacy && !logs && strcmp(vr_db_result_value(row, 0, 3, NULL), "t"))) {
        code = 409;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_json_object_remove(d, "fence_token", &error) ||
        !vr_json_write(d, &payload, &out, &error))
        goto done;
    const char *args[] = {id, payload, logs ? "true" : "false", legacy ? "true" : "false"};
    if (!vr_db_transaction_query(tx, update, 4, args, &row, &error) ||
        !result_json(row, true, NULL, response, &out, &error))
        goto done;
    bool committed = vr_db_transaction_commit(tx, &error);
    tx = NULL;
    if (!committed)
        goto done;
    /* Commit the worker lease before waiting for a legacy business job lock. */
    if (legacy && supplied) {
        vr_db_result_free(row);
        row = NULL;
        if (!vr_db_query_params(db,
                                "UPDATE render_jobs j SET heartbeat_at=e.heartbeat_at,"
                                " lease_until=e.lease_until,progress=e.progress,updated_at=now() "
                                "FROM render_executions e"
                                " WHERE e.id=$1::uuid AND e.render_job_id=j.id AND "
                                "j.lease_owner='render-worker:'||e.id::text"
                                " RETURNING j.id",
                                1, args, &row, &error))
            goto done;
        if (!vr_db_result_rows(row)) {
            code = 409;
            goto done;
        }
    }
    code = 200;
done:
    if (tx)
        vr_db_transaction_rollback(tx);
    vr_db_result_free(row);
    free(payload);
    if (code != 200) {
        free(*response);
        *response = NULL;
    }
    return code;
}

/* Only pinned P2 jobs can be safely dispatched before ordinary manifest assembly lands. */
static int claim_pinned(vr_db_pool *db, const char *id, const char *hash, vr_json_document *d,
                        char **response) {
    static const char empty[] =
        "{\"execution\":null,\"render_spec\":null,\"retry_after_seconds\":5}";
    static const char check[] =
        "WITH req AS (SELECT $3::jsonb p) SELECT CASE "
        "WHEN (jsonb_typeof(p->'available_slots')='number' AND p->>'available_slots' ~ '^[0-9]+$' "
        "AND jsonb_typeof(p->'accepted_transfer_modes')='array' AND "
        "jsonb_typeof(p->'available_encoders')='array') IS NOT TRUE THEN 422 "
        "WHEN (p->>'available_slots')::numeric>18446744073709551615 OR EXISTS(SELECT FROM "
        "jsonb_array_elements((p->'available_encoders')||(p->'accepted_transfer_modes')) v WHERE "
        "jsonb_typeof(v)<>'string') THEN 422 "
        "WHEN jsonb_array_length(p->'available_encoders')>128 OR EXISTS(SELECT FROM "
        "jsonb_array_elements_text(p->'available_encoders') v WHERE octet_length(v)>80 OR v ~ "
        "'[[:cntrl:]]') THEN 400 "
        "WHEN p->>'available_slots'='0' OR NOT ((p->'accepted_transfer_modes') ? 'http') OR "
        "draining OR status IN ('paused','draining') OR last_seen_at<now()-interval '5 minutes' "
        "OR (capabilities->'dub_burn_in'='true'::jsonb) IS NOT TRUE OR COALESCE((SELECT "
        "value_json->'paused'='true'::jsonb FROM app_settings WHERE "
        "key='workflow.global_pause'),false) THEN 200 ELSE 0 END "
        "FROM vr2_render_workers,req WHERE id=$1 AND credential_hash=$2 AND enabled FOR UPDATE";
    static const char take[] =
        "WITH ready AS( "
        "SELECT r.id FROM vr2_render_executions r "
        "JOIN vr2_jobs j ON j.id=r.job_id "
        "JOIN vr2_workflows w ON w.id=r.workflow_id "
        "JOIN tasks t ON t.id=r.task_id "
        "WHERE w.state='running' AND j.state='awaiting' "
        "AND j.external_ticket=r.id::text "
        "AND j.task_id=r.task_id AND j.workflow_id=r.workflow_id AND j.stage='dubbing' AND "
        "r.mode='dub_burn_in' "
        "AND w.task_id=r.task_id AND w.current_stage=j.stage AND t.runtime_owner='rust' "
        "AND r.attempt < 5 "
        "AND r.uploaded_asset_id IS NULL "
        "AND upper(t.status::text) NOT IN ('CANCELED','FAILED') "
        "AND ( "
        "r.state='queued' "
        "OR (r.state IN ('running','uploading') AND r.lease_until<now()) "
        ") "
        "ORDER BY t.priority DESC,r.created_at "
        "FOR UPDATE OF r SKIP LOCKED LIMIT 1 "
        ") "
        ", changed AS (UPDATE vr2_render_executions r SET "
        "worker_id=$1,fence_token=$2,attempt=r.attempt+1,state='running', "
        "progress=0,lease_until=now()+(240*interval '1 second'), "
        "updated_at=now() "
        "FROM ready WHERE r.id=ready.id AND (SELECT count(*) FROM vr2_render_executions WHERE "
        "worker_id=$1 "
        "AND state IN ('running','uploading','canceled','paused') AND lease_until>now()) "
        "< (SELECT max_concurrency FROM vr2_render_workers WHERE id=$1) RETURNING r.*) "
        "SELECT CASE WHEN spec->>'mode'=mode AND spec->>'render_job_id'=job_id::text "
        "AND spec->>'task_id'=task_id::text AND spec ? 'request' "
        "AND jsonb_typeof(spec->'schema_version')='number' AND spec->>'schema_version' ~ "
        "'^[0-9]{1,10}$' "
        "AND (spec->'schema_version') <= '4294967295'::jsonb "
        "AND jsonb_typeof(spec->'artifacts')='array' THEN CASE WHEN NOT EXISTS ( "
        "SELECT FROM jsonb_array_elements(spec->'artifacts') a WHERE "
        "(jsonb_typeof(a->'role')='string' AND jsonb_typeof(a->'storage_key')='string' "
        "AND jsonb_typeof(a->'download_url')='string' "
        "AND coalesce(jsonb_typeof(a->'sha256'),'null') IN ('null','string') "
        "AND (coalesce(jsonb_typeof(a->'size_bytes'),'null')='null' OR "
        "(jsonb_typeof(a->'size_bytes')='number' AND a->>'size_bytes' ~ '^[0-9]+$' "
        "AND a->'size_bytes'<='18446744073709551615'::jsonb))) IS NOT TRUE) "
        "THEN jsonb_build_object('execution',jsonb_build_object('id',id,'worker_id',worker_id, "
        "'render_job_id',job_id,'attempt',attempt,'fence_token',fence_token,'state',state, "
        "'progress',progress,'transfer_mode','http','lease_until',lease_until,'render_spec',spec), "
        "'render_spec',spec,'retry_after_seconds',5)::text END END "
        "FROM (SELECT *,render_spec AS spec FROM changed) c ";
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    vr_error error;
    char *payload = NULL, secret[69] = {0}, password[65];
    size_t size = 0;
    int code = 500;
    if (!vr_json_write(d, &payload, &size, &error))
        goto done;
    const char *args[] = {id, hash, payload};
    if (!vr_db_transaction_begin(db, &tx, &error) ||
        !execution_tx_query(tx, "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
                            0, NULL, &row, &error))
        goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!execution_tx_query(tx, check, 3, args, &row, &error))
        goto done;
    if (!vr_db_result_rows(row)) {
        code = 401;
        goto done;
    }
    int check_code = atoi(vr_db_result_value(row, 0, 0, NULL));
    if (check_code == 200)
        goto none;
    if (check_code) {
        code = check_code;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    const char *lease[] = {id, secret};
    if (!enrollment_token(true, secret, password, &error) ||
        !execution_tx_query(tx, take, 2, lease, &row, &error))
        goto done;
    if (!vr_db_result_rows(row))
        goto none;
    if (!vr_db_result_value(row, 0, 0, NULL)) {
        code = 409;
        goto done;
    }
    if (!result_json(row, true, NULL, response, &size, &error))
        goto done;
    bool committed = vr_db_transaction_commit(tx, &error);
    tx = NULL;
    if (!committed) {
        free(*response);
        *response = NULL;
        goto done;
    }
    code = 200;
    goto done;
none:
    *response = malloc(sizeof empty);
    if (*response) {
        memcpy(*response, empty, sizeof empty);
        code = 200;
    }
done:
    if (tx)
        vr_db_transaction_rollback(tx);
    vr_db_result_free(row);
    free(payload);
    vr_crypto_clear(secret, sizeof secret);
    return code;
}
int vr_worker_wire(vr_db_pool *db, const char *action, const char *id, const char *auth,
                   const char *body, size_t length, bool allow_legacy, char **response) {
    bool local = !strcmp(action, "local_enroll");
    bool enroll = local || !strcmp(action, "enroll"), poll = !strcmp(action, "execution_cancel");
    vr_json_document *d = NULL;
    vr_db_result *row = NULL;
    vr_error error;
    char *payload = NULL;
    size_t payload_size = 0;
    char hash[65], secret[69] = {0}, password[65];
    const char *token = NULL;
    size_t n = 0, out = 0;
    int status = 422;
    *response = NULL;
    if (!poll &&
        (!body || !vr_json_parse(body, length, 2097152, &d, &error) || !vr_json_root_is_object(d)))
        goto done;
    if (local)
        token = "";
    else if (enroll) {
        if (!vr_json_object_string(d, "enrollment_token", &token, &n) || memchr(token, 0, n))
            goto done;
    } else {
        status = 401;
        if (strncasecmp(auth, "Bearer ", 7))
            goto done;
        token = auth + 7;
        n = strlen(token);
    }
    bool legacy = local || !strncmp(token, enroll ? "vre_" : "vrw_", 4);
    if (!enroll && (legacy ? (n < 16 || n > 256)
                           : (strncmp(auth, "Bearer ", 7) || n != 64 ||
                              strspn(token, "0123456789abcdefABCDEF") != 64)))
        goto done;
    if (legacy && !strcmp(action, "claim")) goto done;
    if (legacy && !poll && !allow_legacy) {
        status = 409;
        goto done;
    }
    status = 500;
    if (!wire_hash(token, hash))
        goto done;
    if (!strcmp(action, "claim")) {
        status = claim_pinned(db, id, hash, d, response);
        goto done;
    }
    if (!poll && !enroll && strcmp(action, "heartbeat")) {
        status =
            report_execution(db, id, hash, legacy, !strcmp(action, "execution_logs"), d, response);
        goto done;
    }
    const char *params[] = {hash,   legacy ? "python" : "rust-v2", poll ? id : body, id,
                            secret, local ? "true" : "false"};
    const char *sql = poll ? poll_cancel : node_heartbeat;
    int count = poll ? 3 : 4;
    if (legacy && !poll) {
        const char *fields[] = {"resources", "capabilities", "labels"};
        for (size_t i = 0; i < (enroll ? 3U : 2U); i++) {
            if (!vr_json_object_has(d, fields[i]) ||
                (!enroll && i == 1 && vr_json_object_is_null(d, fields[i])))
                continue;
            if (!vr_json_value_is_object(
                    d, vr_json_object_get_value(d, vr_json_root_value(d), fields[i]))) {
                status = 400;
                goto done;
            }
        }
    }
    if (enroll) {
        status = validate_enroll(d, legacy, local);
        if (status != 200)
            goto done;
        if (!local && (legacy ? (n < 32 || n > 256) : n != 64)) {
            status = 400;
            goto done;
        }
        status = 500;
        if (legacy) {
            unsigned char bytes[48];
            memcpy(secret, "vrw_", 4);
            if (!vr_crypto_random_bytes(bytes, sizeof(bytes)) ||
                !vr_crypto_base64url_encode(bytes, sizeof(bytes), secret + 4, 65, &out) ||
                !wire_hash(secret, password))
                goto done;
            vr_crypto_clear(bytes, sizeof(bytes));
        } else if (!enrollment_token(true, secret, password, &error))
            goto done;
        params[3] = password;
        sql = register_worker;
        count = 6;
    } else if (!poll) {
        const char *s;
        status = 422;
        if (!vr_json_object_string(d, "status", &s, &n) || memchr(s, 0, n) ||
            !vr_json_object_has(d, "resources"))
            goto done;
        if (strcmp(s, "online") && strcmp(s, "busy") && strcmp(s, "paused") &&
            strcmp(s, "draining")) {
            status = 400;
            goto done;
        }
        if (vr_json_object_has(d, "active_execution_ids")) {
            if (!vr_json_object_array_size(d, "active_execution_ids", &n))
                goto done;
            if (n > 64) {
                status = 400;
                goto done;
            }
            for (size_t i = 0; i < n; i++) {
                size_t len;
                if (!vr_json_object_array_string(d, "active_execution_ids", i, &s, &len) ||
                    len != 36 || !execution_uuid_text_valid(s))
                    goto done;
            }
        }
    }
    status = 500;
    if (!poll) {
        if (enroll && !vr_json_object_remove(d, "enrollment_token", &error))
            goto done;
        if (!vr_json_write(d, &payload, &payload_size, &error))
            goto done;
        params[2] = payload;
    }
    if (!vr_db_query_params(db, sql, count, params, &row, &error))
        goto done;
    if (!vr_db_result_rows(row)) {
        status = 401;
        goto done;
    }
    if (enroll && !strcmp(vr_db_result_value(row, 0, 0, NULL), "collision")) {
        status = 409;
        goto done;
    }
    if (result_json(row, true, NULL, response, &out, &error))
        status = 200;
done:
    vr_db_result_free(row);
    vr_json_document_free(d);
    free(payload);
    vr_crypto_clear(secret, sizeof(secret));
    return status;
}
