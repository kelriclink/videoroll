#define _GNU_SOURCE

#include "videoroll/task_read.h"

#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "videoroll/task_publish_reconcile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VR_TASK_METADATA_LIMIT (64U * 1024U * 1024U)
#define VR_TASK_METADATA_KEY "__metadata_storage_key"

/* Chrono's serde DateTime<Utc> uses RFC3339 with Z and AutoSi precision:
 * PostgreSQL timestamptz is microsecond-precise, so emit 0, 3 or 6 digits.
 * Format only Rust's typed DTO fields, never SQL-generated opaque JSON,
 * and retain the underlying timestamp columns for ORDER BY and filters. */
#define VR_UTC_MICROSECONDS(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define VR_UTC_TIMESTAMP(expr) \
    "(to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " VR_UTC_MICROSECONDS(expr) "='000000' THEN ''" \
    " WHEN right(" VR_UTC_MICROSECONDS(expr) ",3)='000' THEN '.'||left(" \
    VR_UTC_MICROSECONDS(expr) ",3) ELSE '.'||" VR_UTC_MICROSECONDS(expr) " END ||'Z')"
#define VR_TYPED_TASK_JSON(alias) \
    "(to_jsonb(" alias ") || jsonb_build_object('created_at'," \
    VR_UTC_TIMESTAMP(alias ".created_at") ",'updated_at'," \
    VR_UTC_TIMESTAMP(alias ".updated_at") "))"


static const char task_view[] =
    "SELECT t.id,t.source_type::text AS source_type,t.source_url,"
    " t.source_license::text AS source_license,t.source_proof_url,"
    " upper(t.status::text) AS status,upper(t.stopped_status::text) AS stopped_status,"
    " t.priority,t.created_by,COALESCE(NULLIF(trim(title.value_json->>'translated_title'),''),"
    " NULLIF(trim(title.value_json->>'source_title'),'')) AS display_title,"
    " metadata.storage_key AS " VR_TASK_METADATA_KEY ","
    " t.error_code,t.error_message,t.retry_count,upload.value AS bilibili_upload,"
    " t.created_at,t.updated_at FROM tasks t"
    " LEFT JOIN app_settings title ON title.key=('task.title.'||t.id::text)"
    " LEFT JOIN LATERAL (SELECT jsonb_build_object('job_id',p.id,'progress',"
    " GREATEST(0,LEAST(100,COALESCE(p.upload_progress,0)))) AS value"
    " FROM publish_jobs p WHERE p.task_id=t.id AND p.platform::text='bilibili'"
    " AND p.state::text='submitting' AND p.upload_active"
    " ORDER BY p.updated_at DESC,p.id DESC LIMIT 1) upload ON true"
    " LEFT JOIN LATERAL (SELECT a.storage_key FROM assets a"
    " WHERE a.task_id=t.id AND a.kind::text='metadata_json'"
    " ORDER BY a.created_at DESC,a.id DESC LIMIT 1) metadata ON true";

bool vr_task_status_valid(const char *status) {
    static const char *const values[] = {
        "CREATED", "INGESTED", "DOWNLOADED", "AUDIO_EXTRACTED", "ASR_DONE",
        "TRANSLATED", "SUBTITLE_READY", "RENDERED", "READY_FOR_REVIEW",
        "APPROVED", "PUBLISHING", "PUBLISHED", "FAILED", "CANCELED"
    };
    size_t index;
    if (status == NULL) {
        return false;
    }
    for (index = 0U; index < sizeof(values) / sizeof(values[0]); ++index) {
        if (strcmp(status, values[index]) == 0) {
            return true;
        }
    }
    return false;
}

void vr_json_payload_clear(vr_json_payload *payload) {
    if (payload == NULL) {
        return;
    }
    free(payload->data);
    payload->data = NULL;
    payload->length = 0U;
}

static bool copy_result_json(vr_db_result *result, size_t row, size_t column,
                             vr_json_payload *payload, vr_error *error) {
    const char *json;
    size_t length = 0U;
    char *copy;
    if (result == NULL || payload == NULL || vr_db_result_is_null(result, row, column)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an empty JSON payload");
        return false;
    }
    json = vr_db_result_value(result, row, column, &length);
    if (json == NULL || length > 4U * 1024U * 1024U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database JSON response exceeds the limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy database JSON response");
        return false;
    }
    memcpy(copy, json, length);
    copy[length] = '\0';
    payload->data = copy;
    payload->length = length;
    return true;
}

static bool query_one_json(vr_db_pool *database, const char *sql, int parameter_count,
                           const char *const parameters[], bool not_found_when_null,
                           vr_json_payload *payload, bool *not_found, vr_error *error) {
    vr_db_result *result = NULL;
    bool copied;
    if (!vr_db_query_prepared(database, sql, parameter_count, parameters, &result, error)) {
        return false;
    }
    if (vr_db_result_rows(result) == 0U || vr_db_result_is_null(result, 0U, 0U)) {
        *not_found = not_found_when_null;
        vr_db_result_free(result);
        if (!not_found_when_null) {
            payload->data = malloc(3U);
            if (payload->data == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate empty JSON array");
                return false;
            }
            memcpy(payload->data, "[]", 3U);
            payload->length = 2U;
        }
        return true;
    }
    copied = copy_result_json(result, 0U, 0U, payload, error);
    vr_db_result_free(result);
    return copied;
}

static bool valid_task_id_text(const char *value, size_t length) {
    size_t index;
    if (value == NULL || length != 36U) return false;
    for (index = 0U; index < length; ++index) {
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

static bool task_ids_from_payload(const vr_json_payload *payload,
                                  char ids[][37], const char *id_values[],
                                  size_t *count, vr_error *error) {
    vr_json_document *document = NULL;
    size_t item_count = 0U;
    size_t index;
    if (payload == NULL || payload->data == NULL || ids == NULL || id_values == NULL ||
        count == NULL || !vr_json_parse(payload->data, payload->length,
                                        4U * 1024U * 1024U, &document, error)) {
        return false;
    }
    if (!vr_json_array_size(document, &item_count) ||
        item_count > VR_TASK_PUBLISH_RECONCILE_LIMIT) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INTERNAL, "task list has an invalid reconciliation page");
        return false;
    }
    for (index = 0U; index < item_count; ++index) {
        const char *id = NULL;
        size_t id_length = 0U;
        if (!vr_json_array_object_string(document, index, "id", &id, &id_length) ||
            !valid_task_id_text(id, id_length)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INTERNAL, "task list returned an invalid task identifier");
            return false;
        }
        memcpy(ids[index], id, 36U);
        ids[index][36] = '\0';
        id_values[index] = ids[index];
    }
    *count = item_count;
    vr_json_document_free(document);
    return true;
}

static bool format_task_id_array(const char *const ids[], const bool selected[],
                                 size_t count, char *output, size_t capacity,
                                 size_t *selected_count) {
    size_t cursor = 0U;
    size_t index;
    size_t emitted = 0U;
    if (ids == NULL || selected == NULL || output == NULL || selected_count == NULL ||
        count > VR_TASK_PUBLISH_RECONCILE_LIMIT || capacity < 3U) return false;
    output[cursor++] = '{';
    for (index = 0U; index < count; ++index) {
        if (!selected[index]) continue;
        if (!valid_task_id_text(ids[index], strlen(ids[index])) || cursor + 38U > capacity) {
            return false;
        }
        if (emitted > 0U) output[cursor++] = ',';
        memcpy(output + cursor, ids[index], 36U);
        cursor += 36U;
        ++emitted;
    }
    output[cursor++] = '}';
    output[cursor] = '\0';
    *selected_count = emitted;
    return true;
}

static bool refresh_reconciled_task_payload(vr_db_pool *database,
                                            const char *const ids[], size_t count,
                                            const bool repaired[], const char *status,
                                            vr_json_payload *payload, vr_error *error) {
    char sql[4096];
    char selected_array[VR_TASK_PUBLISH_RECONCILE_LIMIT * 37U + 2U];
    char repaired_array[VR_TASK_PUBLISH_RECONCILE_LIMIT * 37U + 2U];
    const char *parameters[3];
    size_t repaired_count = 0U;
    size_t all_count = 0U;
    bool not_found = false;
    int length;
    vr_json_payload refreshed = {0};

    /* Serialize the selected page without changing its order. */
    {
        bool all[VR_TASK_PUBLISH_RECONCILE_LIMIT];
        size_t index;
        for (index = 0U; index < count; ++index) all[index] = true;
        if (!format_task_id_array(ids, all, count, selected_array,
                                  sizeof(selected_array), &all_count) ||
            all_count != count ||
            !format_task_id_array(ids, repaired, count, repaired_array,
                                  sizeof(repaired_array), &repaired_count)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "task ID array serialization failed");
            return false;
        }
    }
    if (repaired_count == 0U) return true;
    length = snprintf(sql, sizeof(sql),
        "WITH requested AS (SELECT r.id,r.ordinality FROM unnest($1::uuid[])"
        " WITH ORDINALITY AS r(id,ordinality))"
        " SELECT COALESCE(json_agg(" VR_TYPED_TASK_JSON("task") " ORDER BY requested.ordinality),"
        " '[]'::json)::text FROM requested"
        " JOIN LATERAL (%s WHERE t.id=requested.id) AS task ON TRUE"
        " WHERE $2::text IS NULL OR requested.id <> ALL($3::uuid[]) OR task.status=$2",
        task_view);
    if (length < 0 || (size_t)length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "reconciled task query exceeds its limit");
        return false;
    }
    parameters[0] = selected_array;
    parameters[1] = status;
    parameters[2] = repaired_array;
    if (!query_one_json(database, sql, 3, parameters, false,
                        &refreshed, &not_found, error)) {
        return false;
    }
    vr_json_payload_clear(payload);
    *payload = refreshed;
    return true;
}

static bool unicode_space(unsigned int codepoint) {
    return (codepoint >= 0x0009U && codepoint <= 0x000DU) || codepoint == 0x0020U ||
           codepoint == 0x0085U || codepoint == 0x00A0U || codepoint == 0x1680U ||
           (codepoint >= 0x2000U && codepoint <= 0x200AU) || codepoint == 0x2028U ||
           codepoint == 0x2029U || codepoint == 0x202FU || codepoint == 0x205FU ||
           codepoint == 0x3000U;
}

static size_t utf8_width(const unsigned char *text, size_t remaining,
                         unsigned int *codepoint) {
    if (remaining == 0U) return 0U;
    if (text[0] < 0x80U) {
        *codepoint = text[0];
        return 1U;
    }
    if (text[0] < 0xE0U && remaining >= 2U) {
        *codepoint = ((unsigned int)(text[0] & 0x1FU) << 6U) |
                     (unsigned int)(text[1] & 0x3FU);
        return 2U;
    }
    if (text[0] < 0xF0U && remaining >= 3U) {
        *codepoint = ((unsigned int)(text[0] & 0x0FU) << 12U) |
                     ((unsigned int)(text[1] & 0x3FU) << 6U) |
                     (unsigned int)(text[2] & 0x3FU);
        return 3U;
    }
    if (remaining >= 4U) {
        *codepoint = ((unsigned int)(text[0] & 0x07U) << 18U) |
                     ((unsigned int)(text[1] & 0x3FU) << 12U) |
                     ((unsigned int)(text[2] & 0x3FU) << 6U) |
                     (unsigned int)(text[3] & 0x3FU);
        return 4U;
    }
    *codepoint = text[0];
    return 1U;
}

static bool trimmed_span(const char *value, size_t length,
                         const char **trimmed, size_t *trimmed_length) {
    const unsigned char *bytes = (const unsigned char *)value;
    size_t start = 0U;
    size_t cursor;
    size_t last_non_space = 0U;
    if (value == NULL || trimmed == NULL || trimmed_length == NULL) return false;
    while (start < length) {
        unsigned int codepoint = 0U;
        const size_t width = utf8_width(bytes + start, length - start, &codepoint);
        if (width == 0U || !unicode_space(codepoint)) break;
        start += width;
    }
    cursor = start;
    while (cursor < length) {
        unsigned int codepoint = 0U;
        const size_t width = utf8_width(bytes + cursor, length - cursor, &codepoint);
        if (width == 0U) return false;
        cursor += width;
        if (!unicode_space(codepoint)) last_non_space = cursor;
    }
    if (last_non_space <= start) {
        *trimmed = value + length;
        *trimmed_length = 0U;
        return true;
    }
    *trimmed = value + start;
    *trimmed_length = last_non_space - start;
    return true;
}

static bool read_metadata_title(const char *storage_root, const char *key,
                                size_t key_length, char **title, size_t *title_length) {
    static const char *const candidates[] = {"title", "fulltitle", "alt_title"};
    char *bytes = NULL;
    size_t bytes_length = 0U;
    vr_json_document *metadata = NULL;
    vr_error ignored_error;
    size_t candidate;
    bool found = false;

    *title = NULL;
    *title_length = 0U;
    if (key == NULL || key_length == 0U || key_length > 1024U ||
        strlen(key) != key_length ||
        !vr_storage_read_file(storage_root, key, VR_TASK_METADATA_LIMIT,
                              &bytes, &bytes_length, &ignored_error)) return false;
    if (bytes_length == 0U || !vr_json_parse((const char *)bytes, bytes_length,
                                       VR_TASK_METADATA_LIMIT, &metadata, &ignored_error) ||
        !vr_json_root_is_object(metadata)) {
        vr_json_document_free(metadata);
        free(bytes);
        return false;
    }
    for (candidate = 0U; candidate < sizeof(candidates) / sizeof(candidates[0]); ++candidate) {
        const char *raw;
        size_t raw_length;
        const char *trimmed;
        size_t trimmed_length;
        if (vr_json_object_string(metadata, candidates[candidate], &raw, &raw_length) &&
            trimmed_span(raw, raw_length, &trimmed, &trimmed_length) &&
            trimmed_length > 0U) {
            char *copy = malloc(trimmed_length + 1U);
            if (copy != NULL) {
                memcpy(copy, trimmed, trimmed_length);
                copy[trimmed_length] = '\0';
                *title = copy;
                *title_length = trimmed_length;
                found = true;
            }
            break;
        }
    }
    vr_json_document_free(metadata);
    free(bytes);
    return found;
}

static bool payload_title_empty(const vr_json_document *document, bool array,
                                size_t index) {
    const char *title;
    size_t length;
    const bool is_string = array
        ? vr_json_array_object_string(document, index, "display_title", &title, &length)
        : vr_json_object_string(document, "display_title", &title, &length);
    const char *trimmed;
    size_t trimmed_length;
    return !is_string || !trimmed_span(title, length, &trimmed, &trimmed_length) ||
           trimmed_length == 0U;
}

static bool enrich_task_payload(const char *storage_root, vr_json_payload *payload,
                                vr_error *error) {
    vr_json_document *document = NULL;
    size_t count = 1U;
    size_t index;
    bool array;
    char *serialized = NULL;
    size_t serialized_length = 0U;
    if (payload == NULL || payload->data == NULL ||
        !vr_json_parse(payload->data, payload->length, 4U * 1024U * 1024U,
                       &document, error)) {
        return false;
    }
    array = !vr_json_root_is_object(document);
    if (array && !vr_json_array_size(document, &count)) {
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_INTERNAL, "task list response is not a JSON array");
        return false;
    }
    for (index = 0U; index < count; ++index) {
        const char *key;
        size_t key_length;
        char *title = NULL;
        size_t title_length = 0U;
        const bool has_key = array
            ? vr_json_array_object_string(document, index, VR_TASK_METADATA_KEY,
                                          &key, &key_length)
            : vr_json_object_string(document, VR_TASK_METADATA_KEY, &key, &key_length);
        if (has_key && payload_title_empty(document, array, index) &&
            read_metadata_title(storage_root, key, key_length, &title, &title_length)) {
            const bool set = array
                ? vr_json_array_object_set_string(document, index, "display_title",
                                                  title, title_length, error)
                : vr_json_object_set_string(document, "display_title", title,
                                            title_length, error);
            if (!set) {
                free(title);
                vr_json_document_free(document);
                return false;
            }
        }
        free(title);
        if (array) {
            if (!vr_json_array_object_remove(document, index, VR_TASK_METADATA_KEY, error)) {
                vr_json_document_free(document);
                return false;
            }
        } else if (!vr_json_object_remove(document, VR_TASK_METADATA_KEY, error)) {
            vr_json_document_free(document);
            return false;
        }
    }
    if (!vr_json_write(document, &serialized, &serialized_length, error)) {
        vr_json_document_free(document);
        return false;
    }
    vr_json_document_free(document);
    free(payload->data);
    payload->data = serialized;
    payload->length = serialized_length;
    return true;
}

vr_task_read_status vr_task_list_json(vr_db_pool *database, const char *storage_root,
                                      const char *status,
                                      long long limit, vr_json_payload *payload,
                                      vr_error *error) {
    char sql[4096];
    char limit_text[32];
    const char *parameters[2];
    char task_ids[VR_TASK_PUBLISH_RECONCILE_LIMIT][37];
    const char *task_id_values[VR_TASK_PUBLISH_RECONCILE_LIMIT];
    bool repaired[VR_TASK_PUBLISH_RECONCILE_LIMIT] = {false};
    size_t task_count = 0U;
    bool not_found = false;
    bool any_repaired = false;
    size_t index;
    int length;

    if (database == NULL || storage_root == NULL || payload == NULL || limit < 1 || limit > 500 ||
        (status != NULL && !vr_task_status_valid(status))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task list query");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(sql, sizeof(sql), "WITH selected AS (%s"
                      " WHERE ($1::text IS NULL OR upper(t.status::text)=$1)"
                      " ORDER BY t.created_at DESC LIMIT $2::bigint)"
                      " SELECT COALESCE(json_agg(" VR_TYPED_TASK_JSON("selected") " ORDER BY created_at DESC),"
                      "'[]'::json)::text FROM selected", task_view);
    if (length < 0 || (size_t)length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task list SQL exceeds its limit");
        return VR_TASK_READ_ERROR;
    }
    length = snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(limit_text)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = status;
    parameters[1] = limit_text;
    if (!query_one_json(database, sql, 2, parameters, false,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (!task_ids_from_payload(payload, task_ids, task_id_values,
                               &task_count, error) ||
        !vr_task_publish_reconcile(database, task_id_values, task_count,
                                   repaired, task_count, error)) {
        vr_json_payload_clear(payload);
        return VR_TASK_READ_ERROR;
    }
    for (index = 0U; index < task_count; ++index) {
        any_repaired = any_repaired || repaired[index];
    }
    if (any_repaired &&
        !refresh_reconciled_task_payload(database, task_id_values, task_count,
                                         repaired, status, payload, error)) {
        vr_json_payload_clear(payload);
        return VR_TASK_READ_ERROR;
    }
    if (!enrich_task_payload(storage_root, payload, error)) {
        vr_json_payload_clear(payload);
        return VR_TASK_READ_ERROR;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_get_json(vr_db_pool *database, const char *storage_root,
                                     const char *task_id,
                                     vr_json_payload *payload, vr_error *error) {
    char sql[4096];
    const char *parameters[1];
    const char *task_ids[1];
    bool repaired[1] = {false};
    bool not_found = false;
    int length;
    if (database == NULL || storage_root == NULL || task_id == NULL || payload == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    task_ids[0] = task_id;
    if (!vr_task_publish_reconcile(database, task_ids, 1U, repaired, 1U, error)) {
        return VR_TASK_READ_ERROR;
    }
    length = snprintf(sql, sizeof(sql), "SELECT " VR_TYPED_TASK_JSON("task") "::text FROM (%s"
                      " WHERE t.id=$1::uuid) AS task", task_view);
    if (length < 0 || (size_t)length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task lookup SQL exceeds its limit");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = task_id;
    if (!query_one_json(database, sql, 1, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    if (!enrich_task_payload(storage_root, payload, error)) {
        vr_json_payload_clear(payload);
        return VR_TASK_READ_ERROR;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_pipeline_json(vr_db_pool *database, const char *task_id,
                                         long long limit, vr_json_payload *payload,
                                         vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('task_id',t.id,'task_status',upper(t.status::text),"
        " 'workflow',CASE WHEN w.id IS NULL THEN NULL ELSE jsonb_build_object("
        " 'id',w.id,'generation',w.generation,'state',w.state,"
        " 'current_stage',w.current_stage,'updated_at'," VR_UTC_TIMESTAMP("w.updated_at") ") END,"
        " 'jobs',jobs.items,'has_more',jobs.has_more)::text"
        " FROM tasks t LEFT JOIN LATERAL ("
        " SELECT id,generation,state,current_stage,updated_at FROM pipeline_runs"
        " WHERE task_id=t.id AND engine='rust-v2'"
        " ORDER BY generation DESC NULLS LAST,id DESC LIMIT 1"
        " ) w ON true CROSS JOIN LATERAL ("
        " SELECT COALESCE(jsonb_agg(item ORDER BY n) FILTER (WHERE n<=$2::int),"
        " '[]'::jsonb) AS items,count(*)>$2::int AS has_more FROM ("
        " SELECT row_number() OVER (ORDER BY j.updated_at DESC,j.id DESC) AS n,"
        " jsonb_build_object('id',j.id,'stage',j.stage,'state',j.status,"
        " 'attempts',j.attempt_count,'max_attempts',j.max_attempts,"
        " 'needs_review',j.status='unknown',"
        " 'render',CASE WHEN r.id IS NULL THEN NULL ELSE jsonb_build_object("
        " 'id',r.id,'state',r.state,'progress',r.progress,'mode',r.mode) END,"
        " 'last_error',left(j.last_error,1024),"
        " 'available_at'," VR_UTC_TIMESTAMP("j.available_at") ","
        " 'lease_until'," VR_UTC_TIMESTAMP("j.lease_until") ","
        " 'updated_at'," VR_UTC_TIMESTAMP("j.updated_at") ") AS item"
        " FROM operation_inbox j LEFT JOIN render_executions r ON r.job_id=j.id"
        " AND r.task_id=t.id AND r.workflow_id=w.id AND r.runtime_engine='rust-v2'"
        " WHERE j.workflow_id=w.id AND j.task_id=t.id"
        " AND j.runtime_engine='rust-v2' AND j.generation=w.generation"
        " ORDER BY j.updated_at DESC,j.id DESC LIMIT ($2::int+1)"
        " ) recent) jobs WHERE t.id=$1::uuid";
    char limit_text[16];
    bool not_found = false;
    if (database == NULL || task_id == NULL || payload == NULL || limit < 1 || limit > 100) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task pipeline lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    (void)snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    const char *parameters[] = {task_id, limit_text};
    if (!query_one_json(database, sql, 2, parameters, true, payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    vr_error_clear(error);
    return not_found ? VR_TASK_READ_NOT_FOUND : VR_TASK_READ_OK;
}

vr_task_read_status vr_task_get_visible_json(vr_db_pool *database,
                                             const char *task_id,
                                             vr_json_payload *payload,
                                             vr_error *error) {
    char sql[4096];
    const char *parameters[1] = {task_id};
    bool not_found = false;
    int length;
    if (database == NULL || task_id == NULL || payload == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(sql, sizeof(sql),
        "SELECT (" VR_TYPED_TASK_JSON("task") "-'__metadata_storage_key')::text FROM (%s"
        " WHERE t.id=$1::uuid) AS task", task_view);
    if (length < 0 || (size_t)length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task lookup SQL exceeds its limit");
        return VR_TASK_READ_ERROR;
    }
    if (!query_one_json(database, sql, 1, parameters, true,
                        payload, &not_found, error)) return VR_TASK_READ_ERROR;
    if (not_found) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_assets_json(vr_db_pool *database, const char *task_id,
                                        vr_json_payload *payload, vr_error *error) {
    static const char query[] =
        "SELECT CASE WHEN EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid) THEN "
        "COALESCE((SELECT json_agg(json_build_object('id',a.id,'task_id',a.task_id,"
        " 'kind',a.kind::text,'storage_key',a.storage_key,'sha256',a.sha256,"
        " 'size_bytes',a.size_bytes,'duration_ms',a.duration_ms,'created_at'," VR_UTC_TIMESTAMP("a.created_at") ")"
        " ORDER BY a.created_at ASC,a.id ASC)::text FROM assets a WHERE a.task_id=$1::uuid),"
        "'[]') ELSE NULL END";
    const char *parameters[1];
    bool not_found = false;
    if (database == NULL || task_id == NULL || payload == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task asset lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    parameters[0] = task_id;
    if (!query_one_json(database, query, 1, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

int vr_task_asset_open(vr_db_pool *database, const char *storage_root,
                       const char *task_id, const char *asset_id,
                       char **storage_key, uint64_t *file_size,
                       vr_error *error) {
    static const char query[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid AND id=$2::uuid";
    const char *parameters[2];
    vr_db_result *result = NULL;
    const char *key;
    size_t key_length = 0U;
    char *key_copy = NULL;
    uint64_t opened_size = 0U;
    int descriptor;

    if (storage_key != NULL) *storage_key = NULL;
    if (file_size != NULL) *file_size = 0U;
    if (database == NULL || storage_root == NULL || task_id == NULL ||
        asset_id == NULL || storage_key == NULL || file_size == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task asset file lookup");
        return -1;
    }
    parameters[0] = task_id;
    parameters[1] = asset_id;
    if (!vr_db_query_prepared(database, query, 2, parameters, &result, error)) {
        return -1;
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_NOT_FOUND, "asset not found");
        return -1;
    }
    key = vr_db_result_value(result, 0U, 0U, &key_length);
    if (key == NULL || !vr_storage_key_valid(key, key_length)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return -1;
    }
    key_copy = malloc(key_length + 1U);
    if (key_copy == NULL) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy asset storage key");
        return -1;
    }
    memcpy(key_copy, key, key_length);
    key_copy[key_length] = '\0';
    vr_db_result_free(result);

    descriptor = vr_storage_open_file(storage_root, key_copy, &opened_size, error);
    if (descriptor < 0) {
        /* The Rust handler reports a registered row with a missing file as an
         * I/O failure (500), while a missing asset row itself is a 404. */
        if (error != NULL && error->code == VR_ERROR_NOT_FOUND) {
            vr_error_set(error, VR_ERROR_INTERNAL, "asset file is unavailable");
        }
        free(key_copy);
        return -1;
    }
    if (opened_size == 0U) {
        (void)close(descriptor);
        free(key_copy);
        vr_error_set(error, VR_ERROR_NOT_FOUND, "asset file is empty");
        return -1;
    }
    *storage_key = key_copy;
    *file_size = opened_size;
    vr_error_clear(error);
    return descriptor;
}

vr_task_read_status vr_task_subtitle_jobs_json(vr_db_pool *database,
                                               const char *task_id, long long limit,
                                               vr_json_payload *payload,
                                               vr_error *error) {
    static const char query[] =
        "WITH visible AS (SELECT id FROM tasks WHERE id=$1::uuid), rows AS ("
        " SELECT jsonb_build_object('id',r.id,'task_id',r.task_id,'status',r.status,"
        " 'progress',r.progress,'error_message',r.error_message,'created_at',r.created_at,"
        " 'updated_at',r.updated_at) AS data,r.created_at,r.id"
        " FROM (SELECT s.id,s.task_id,s.status::text AS status,s.progress,s.error_message,"
        " s.created_at,s.updated_at FROM subtitle_jobs s WHERE s.task_id=$1::uuid"
        " UNION ALL SELECT j.id,j.task_id,CASE WHEN j.state='pending' THEN 'queued'"
        " WHEN j.state='awaiting' THEN 'processing' ELSE j.state END AS status,"
        " CASE WHEN j.state='succeeded' THEN 100 ELSE 0 END AS progress,j.last_error AS error_message,"
        " j.created_at,j.updated_at FROM vr2_jobs j WHERE j.task_id=$1::uuid AND j.stage='subtitle'"
        " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.id=j.id)) r"
        " ORDER BY r.created_at DESC,r.id DESC LIMIT $2::bigint)"
        " SELECT CASE WHEN EXISTS(SELECT 1 FROM visible) THEN "
        " COALESCE(json_agg(data ORDER BY created_at DESC,id DESC),'[]'::json)::text"
        " ELSE NULL END FROM rows";
    char limit_text[32];
    const char *parameters[2];
    bool not_found = false;
    int length;
    if (database == NULL || task_id == NULL || payload == NULL || limit < 1 || limit > 500) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(limit_text)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "subtitle job limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = task_id;
    parameters[1] = limit_text;
    if (!query_one_json(database, query, 2, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_playout_assets_json(vr_db_pool *database,
                                                const char *task_id,
                                                vr_json_payload *payload,
                                                vr_error *error) {
    static const char query[] =
        "SELECT CASE WHEN EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid) THEN "
        "COALESCE((SELECT json_agg(data ORDER BY created_at DESC)::text FROM ("
        " SELECT jsonb_build_object('id',p.id,'status',p.status,'task_id',p.task_id,"
        " 'asset_id',p.asset_id,'ffplayout_channel_id',p.ffplayout_channel_id,"
        " 'playout_path',p.relative_media_path,'relative_media_path',p.relative_media_path,"
        " 'transfer_mode',p.transfer_mode,'source_checksum',p.source_checksum,"
        " 'created_at',p.created_at,'updated_at',p.updated_at) AS data,p.created_at"
        " FROM playout_asset_links p WHERE p.task_id=$1::uuid"
        " AND p.status='ready' AND p.asset_id IS NOT NULL) links), '[]') ELSE NULL END";
    const char *parameters[1];
    bool not_found = false;
    if (database == NULL || task_id == NULL || payload == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid playout asset lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    parameters[0] = task_id;
    if (!query_one_json(database, query, 1, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_converted_videos_json(vr_db_pool *database,
                                                  long long limit,
                                                  vr_json_payload *payload,
                                                  vr_error *error) {
    static const char query[] =
        "WITH candidates AS (SELECT a.id,a.task_id,a.kind::text AS kind,a.storage_key,"
        " a.sha256,a.size_bytes,a.duration_ms,a.created_at FROM assets a"
        " WHERE a.kind::text='video_final' ORDER BY a.created_at DESC,a.id DESC LIMIT $1::bigint),"
        " latest AS (SELECT DISTINCT ON(task_id) * FROM candidates"
        " ORDER BY task_id,created_at DESC,id DESC),"
        " selected AS (SELECT * FROM latest ORDER BY created_at DESC,id DESC LIMIT $2::bigint)"
        " SELECT COALESCE(json_agg(data ORDER BY created_at DESC,id DESC),'[]'::json)::text"
        " FROM (SELECT jsonb_build_object('task'," VR_TYPED_TASK_JSON("task") "-'__metadata_storage_key',"
        " 'final_asset',jsonb_build_object('id',final.id,'task_id',final.task_id,'kind',final.kind,"
        " 'storage_key',final.storage_key,'sha256',final.sha256,'size_bytes',final.size_bytes,"
        " 'duration_ms',final.duration_ms,'created_at'," VR_UTC_TIMESTAMP("final.created_at") "),"
        " 'cover_asset',(SELECT jsonb_build_object('id',cover.id,'task_id',cover.task_id,"
        " 'kind',cover.kind::text,'storage_key',cover.storage_key,'sha256',cover.sha256,"
        " 'size_bytes',cover.size_bytes,'duration_ms',cover.duration_ms,'created_at'," VR_UTC_TIMESTAMP("cover.created_at") ")"
        " FROM assets cover WHERE cover.task_id=final.task_id AND cover.kind::text='cover_image'"
        " ORDER BY cover.created_at DESC,cover.id DESC LIMIT 1),"
        " 'display_title',task.display_title) AS data,final.created_at,final.id"
        " FROM selected final JOIN LATERAL (SELECT * FROM ("
        " SELECT t.id,t.source_type::text AS source_type,t.source_url,"
        " t.source_license::text AS source_license,t.source_proof_url,"
        " upper(t.status::text) AS status,upper(t.stopped_status::text) AS stopped_status,"
        " t.priority,t.created_by,COALESCE(NULLIF(trim(title.value_json->>'translated_title'),''),"
        " NULLIF(trim(title.value_json->>'source_title'),'')) AS display_title,"
        " t.error_code,t.error_message,t.retry_count,upload.value AS bilibili_upload,"
        " t.created_at,t.updated_at FROM tasks t"
        " LEFT JOIN app_settings title ON title.key=('task.title.'||t.id::text)"
        " LEFT JOIN LATERAL (SELECT jsonb_build_object('job_id',p.id,'progress',"
        " GREATEST(0,LEAST(100,COALESCE(p.upload_progress,0)))) AS value"
        " FROM publish_jobs p WHERE p.task_id=t.id AND p.platform::text='bilibili'"
        " AND p.state::text='submitting' AND p.upload_active"
        " ORDER BY p.updated_at DESC,p.id DESC LIMIT 1) upload ON true"
        " ) task WHERE task.id=final.task_id) task ON true) converted";
    char candidate_limit[32];
    char result_limit[32];
    const char *parameters[2];
    bool not_found = false;
    int length;

    if (database == NULL || payload == NULL || limit < 1 || limit > 200) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid converted video query");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(candidate_limit, sizeof(candidate_limit), "%lld", limit * 5LL);
    if (length < 0 || (size_t)length >= sizeof(candidate_limit)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "converted video candidate limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    length = snprintf(result_limit, sizeof(result_limit), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(result_limit)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "converted video limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = candidate_limit;
    parameters[1] = result_limit;
    if (!query_one_json(database, query, 2, parameters, false,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_dubbing_jobs_json(vr_db_pool *database,
                                              const char *task_id,
                                              long long limit,
                                              vr_json_payload *payload,
                                              vr_error *error) {
    static const char query_prefix[] =
        "WITH visible AS (SELECT id FROM tasks WHERE id=$1::uuid), source AS ("
        " SELECT j.id,j.task_id,j.state::text AS job_state,j.payload,j.result,j.operation_key,"
        " j.last_error,j.attempts,j.max_attempts,j.created_at,j.updated_at,s.id AS subtitle_job_id,"
        " r.output_video_key,r.source_video_key,r.source_srt_key,e.render_spec AS p2_spec,"
        " e.progress AS p2_progress,e.id AS p2_execution_id"
        " FROM vr2_jobs j LEFT JOIN vr2_jobs s ON s.workflow_id=j.workflow_id AND s.stage='subtitle'"
        " LEFT JOIN vr2_dubbing_runs r ON r.job_id=j.id"
        " LEFT JOIN render_executions e ON e.job_id=j.id AND e.runtime_engine='rust-v2'"
        " AND e.mode='dub_burn_in' WHERE j.task_id=$1::uuid AND j.stage='dubbing'),"
        " current_rows AS (SELECT jsonb_build_object('id',id,'task_id',task_id,"
        " 'subtitle_job_id',subtitle_job_id,'status',CASE job_state"
        " WHEN 'pending' THEN 'queued' WHEN 'awaiting' THEN CASE WHEN p2_spec IS NOT NULL"
        " THEN 'rendering' ELSE 'preparing' END WHEN 'running' THEN"
        " CASE WHEN result#>>'{dubbing_progress,phase}' IN ('preparing','synthesizing','aligning','mixing')"
        " THEN result#>>'{dubbing_progress,phase}' ELSE 'preparing' END"
        " WHEN 'succeeded' THEN 'succeeded' WHEN 'unknown' THEN 'needs_review' ELSE job_state END,"
        " 'progress',CASE WHEN job_state='succeeded' THEN 100"
        " WHEN job_state='awaiting' AND p2_spec IS NOT NULL THEN 96+"
        " LEAST(99,GREATEST(0,COALESCE(p2_progress,0))) / 25"
        " WHEN job_state='running' AND jsonb_typeof(result#>'{dubbing_progress,progress}')='number'"
        " AND (result#>>'{dubbing_progress,progress}') ~ '^[0-9]+$'"
        " THEN LEAST(96,(result#>>'{dubbing_progress,progress}')::numeric)::integer ELSE 0 END,"
        " 'operation_key',operation_key,'request',payload,'output',jsonb_build_object("
        " 'engine',CASE WHEN jsonb_typeof(result->'engine')='string' THEN result->>'engine'"
        " WHEN jsonb_typeof(result#>'{dubbing_progress,engine}')='string'"
        " THEN result#>>'{dubbing_progress,engine}' ELSE 'native' END,"
        " 'stage',CASE WHEN jsonb_typeof(result#>'{dubbing_progress,stage}')='string'"
        " THEN result#>>'{dubbing_progress,stage}' ELSE NULL END,"
        " 'quality_review',result->'quality_review','attempt',attempts,'max_attempts',max_attempts,"
        " 'segments_completed',CASE WHEN jsonb_typeof(result#>'{dubbing_progress,segments_completed}')='number'"
        " AND (result#>>'{dubbing_progress,segments_completed}') ~ '^[0-9]+$'"
        " AND (result#>>'{dubbing_progress,segments_completed}')::numeric<=18446744073709551615::numeric"
        " THEN result#>'{dubbing_progress,segments_completed}' ELSE NULL END,"
        " 'segments_total',CASE WHEN jsonb_typeof(result#>'{dubbing_progress,segments_total}')='number'"
        " AND (result#>>'{dubbing_progress,segments_total}') ~ '^[0-9]+$'"
        " AND (result#>>'{dubbing_progress,segments_total}')::numeric<=18446744073709551615::numeric"
        " THEN result#>'{dubbing_progress,segments_total}' ELSE NULL END,"
        " 'video_key',output_video_key,'subtitle_video_key',source_video_key,"
        " 'subtitle_srt_key',source_srt_key,'render_job_id',p2_execution_id,"
        " 'audio_key',p2_spec#>'{request,audio_key}','voice_key',p2_spec#>'{request,voice_key}',"
        " 'aligned_srt_key',p2_spec#>'{request,srt_key}'),'error_message',last_error,"
        " 'created_at'," VR_UTC_TIMESTAMP("created_at") ",'updated_at'," VR_UTC_TIMESTAMP("updated_at") ") AS data,created_at,id,1 AS source_order"
        " FROM source ORDER BY created_at DESC LIMIT $2::bigint),";
    static const char query_suffix[] =
        " historical_rows AS (SELECT jsonb_build_object('id',d.id,'task_id',d.task_id,"
        " 'subtitle_job_id',d.subtitle_job_id,'status',d.status,'progress',d.progress,"
        " 'operation_key',d.operation_key,'request','{}'::jsonb,"
        " 'output',jsonb_build_object('video_key',d.output_json->>'video_key'),"
        " 'error_message',d.error_message,'created_at',d.created_at,'updated_at',d.updated_at) AS data,"
        " d.created_at,d.id,2 AS source_order FROM dubbing_jobs d JOIN operation_inbox i"
        " ON i.task_id=d.task_id AND i.runtime_engine='rust-historical-p2-render'"
        " AND i.status='completed' AND i.result_json->>'historical_dubbing_id'=d.id::text"
        " AND i.result_json->>'video_key'=d.output_json->>'video_key'"
        " WHERE d.task_id=$1::uuid AND d.status='succeeded'"
        " ORDER BY d.created_at DESC LIMIT $2::bigint), rows AS ("
        " SELECT * FROM current_rows UNION ALL SELECT * FROM historical_rows)"
        " SELECT CASE WHEN EXISTS(SELECT 1 FROM visible) THEN"
        " COALESCE(json_agg(data ORDER BY source_order,created_at DESC,id DESC),'[]'::json)::text"
        " ELSE NULL END FROM rows";
    char query[8192];
    char limit_text[32];
    const char *parameters[2];
    bool not_found = false;
    int length;

    if (database == NULL || task_id == NULL || payload == NULL || limit < 1 || limit > 500) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid dubbing job lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(query, sizeof(query), "%s%s", query_prefix, query_suffix);
    if (length < 0 || (size_t)length >= sizeof(query)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "dubbing job query exceeds its limit");
        return VR_TASK_READ_ERROR;
    }
    length = snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(limit_text)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "dubbing job limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = task_id;
    parameters[1] = limit_text;
    if (!query_one_json(database, query, 2, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

vr_task_read_status vr_task_publish_jobs_json(vr_db_pool *database,
                                              const char *task_id,
                                              long long limit,
                                              vr_json_payload *payload,
                                              vr_error *error) {
    static const char query_part_one[] =
        "WITH visible AS (SELECT id FROM tasks WHERE id=$1::uuid),"
        " flags AS (SELECT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid"
        " AND request_json->>'runtime'='rust-mixed-v1') AS mixed),"
        " mixed_rows AS (SELECT jsonb_build_object('id',p.id,'task_id',p.task_id,"
        " 'batch_id',p.batch_id,'platform',p.platform::text,'state',CASE"
        " WHEN p.state::text='submitted' AND p.response_json->>'receipt_verified'='false'"
        " AND NULLIF(p.external_id,'') IS NULL AND NULLIF(p.external_url,'') IS NULL"
        " THEN 'unknown' ELSE p.state::text END,'aid',p.aid::text,'bvid',p.bvid,"
        " 'external_id',p.external_id,'external_url',p.external_url,'account_id',p.account_id,"
        " 'upload_progress',p.upload_progress,'upload_active',p.upload_active,"
        " 'tag_analysis',p.response_json->'tag_analysis','activity',p.response_json->'activity',"
        " 'submitted_tags',COALESCE(p.response_json#>'{activity,submitted_tags}',"
        " p.meta_json#>'{meta,tags}'),'started_at',p.started_at,'finished_at',p.finished_at,"
        " 'created_at',p.created_at,'updated_at',p.updated_at) AS data,p.created_at,p.id"
        " FROM publish_jobs p WHERE p.task_id=$1::uuid AND (SELECT mixed FROM flags)"
        " ORDER BY p.created_at DESC,p.id DESC LIMIT $2::bigint),"
        " v2_source AS (SELECT j.id,j.task_id,j.state::text AS job_state,j.result,"
        " j.last_error,j.started_at,j.finished_at,j.created_at,j.updated_at,"
        " CASE WHEN j.result ? 'bvid' THEN j.result->'bvid' ELSE j.result->'external_id' END AS receipt_id"
        " FROM vr2_jobs j WHERE j.task_id=$1::uuid AND j.stage='publish'"
        " AND NOT (SELECT mixed FROM flags) ORDER BY j.created_at DESC,j.id DESC LIMIT $2::bigint),"
        " v2_rows AS (SELECT jsonb_build_object('id',id,'task_id',task_id,'batch_id',NULL,"
        " 'platform',CASE WHEN result->'native_bilibili'='true'::jsonb THEN 'bilibili'"
        " WHEN jsonb_typeof(result->'platform')='string' THEN result->>'platform' ELSE 'unknown' END,"
        " 'state',CASE WHEN result->'confirmed'='true'::jsonb"
        " AND jsonb_typeof(receipt_id)='string' AND octet_length(receipt_id#>>'{}') BETWEEN 6 AND 200"
        " THEN 'published' WHEN job_state='succeeded' THEN 'failed'"
        " WHEN job_state='running' THEN 'submitting' ELSE job_state END,"
        " 'aid',result->'aid','bvid',result->'bvid',"
        " 'auto_dub_p2',COALESCE((SELECT jsonb_build_object('state',p2.state,'title',p2.title,"
        " 'error',p2.last_error,'dub_job_id',p2.dubbing_job_id,'cid',p2.uploaded_cid,"
        " 'retry_supported',p2.state='failed') FROM vr2_bilibili_p2_appends p2"
        " WHERE p2.publish_job_id=v2_source.id AND p2.task_id=v2_source.task_id),"
        /* Rust Value::as_i64 rejects unsigned/float-only numbers even
         * when numerically greater than one. Actual P2 append evidence
         * remains authoritative over this legacy multipart fallback. */
        " CASE WHEN jsonb_typeof(result->'parts')='number'"
        " AND (result->>'parts') ~ '^[0-9]+$'"
        " AND (result->>'parts')::numeric BETWEEN 2 AND 9223372036854775807::numeric"
        " THEN jsonb_build_object('state','published','retry_supported',false) ELSE NULL END),"
        " 'external_id',result->'external_id','external_url',result->'external_url',"
        " 'tag_analysis',result->'tag_analysis','activity',result->'activity',"
        " 'submitted_tags',COALESCE(result#>'{submitted_meta,tags}',result#>'{activity,submitted_tags}'),";
    static const char query_part_two[] =
        " 'account_id',NULL,'upload_progress',CASE WHEN result->'confirmed'='true'::jsonb"
        " AND jsonb_typeof(receipt_id)='string' AND octet_length(receipt_id#>>'{}') BETWEEN 6 AND 200"
        " THEN 100 ELSE 0 END,'upload_active',job_state='running','started_at'," VR_UTC_TIMESTAMP("started_at") ","
        " 'finished_at'," VR_UTC_TIMESTAMP("finished_at") ",'error_message',last_error,'created_at'," VR_UTC_TIMESTAMP("created_at") ","
        " 'updated_at'," VR_UTC_TIMESTAMP("updated_at") ") AS data,created_at,id FROM v2_source),";
    static const char query_part_social[] =
        " social_rows AS (SELECT jsonb_build_object('id',s.id,'task_id',s.task_id,"
        " 'batch_id',NULL,'platform',s.platform,'state',CASE WHEN s.state IN"
        " ('queued','dispatching','accepted') THEN 'submitting' ELSE s.state END,"
        " 'aid',NULL,'bvid',NULL,'external_id',s.external_id,'external_url',s.external_url,"
        " 'account_id',s.account_id,'upload_progress',CASE WHEN s.state IN ('submitted','published')"
        " THEN 100 ELSE 0 END,'upload_active',s.state IN ('queued','dispatching','accepted'),"
        " 'started_at'," VR_UTC_TIMESTAMP("s.dispatched_at") ",'finished_at'," VR_UTC_TIMESTAMP("s.finished_at") ",'error_message',s.last_error,"
        " 'created_at'," VR_UTC_TIMESTAMP("s.created_at") ",'updated_at'," VR_UTC_TIMESTAMP("s.updated_at") ") AS data,s.created_at,s.id"
        " FROM vr2_social_publish_intents s WHERE s.task_id=$1::uuid"
        " AND NOT (SELECT mixed FROM flags) ORDER BY s.created_at DESC LIMIT $2::bigint),";
    static const char query_part_history[] =
        " historical_rows AS (SELECT jsonb_build_object('id',p.id,'task_id',p.task_id,"
        " 'batch_id',p.batch_id,'platform',p.platform::text,'state',p.state::text,"
        " 'aid',p.aid::text,'bvid',p.bvid,'external_id',p.external_id,'external_url',p.external_url,"
        " 'account_id',p.account_id,'upload_progress',p.upload_progress,"
        " 'upload_active',p.upload_active,'started_at',p.started_at,'finished_at',p.finished_at,"
        " 'created_at',p.created_at,'updated_at',p.updated_at,'auto_dub_p2',CASE"
        " WHEN i.id IS NOT NULL THEN jsonb_build_object('state',i.p2_state,'title',i.p2_title,"
        " 'error',i.p2_last_error,'dub_job_id',i.request_json->>'historical_dubbing_id',"
        " 'cid',i.p2_uploaded_cid,'retry_supported',false)"
        " WHEN p.response_json->'auto_dub_p2' IS NOT NULL THEN jsonb_build_object("
        " 'state',p.response_json->'auto_dub_p2'->>'state',"
        " 'title',p.response_json->'auto_dub_p2'->>'title') ELSE NULL END) AS data,p.created_at,p.id"
        " FROM publish_jobs p LEFT JOIN operation_inbox i ON i.id=p.id AND i.task_id=p.task_id"
        " AND i.runtime_engine='rust-historical-p2-append'"
        " WHERE p.task_id=$1::uuid AND p.platform::text='bilibili' AND p.state::text='published'"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs j WHERE j.id=p.id)"
        " AND EXISTS(SELECT 1 FROM operation_inbox r WHERE r.task_id=p.task_id"
        " AND r.runtime_engine='rust-historical-p2-render' AND r.status='completed')"
        " AND NOT (SELECT mixed FROM flags) ORDER BY p.created_at DESC LIMIT $2::bigint),";
    static const char query_part_three[] =
        " combined AS (SELECT data,created_at,id,1 AS source_order FROM v2_rows"
        " UNION ALL SELECT data,created_at,id,2 AS source_order FROM social_rows"
        " UNION ALL SELECT data,created_at,id,3 AS source_order FROM historical_rows)"
        " SELECT CASE WHEN NOT EXISTS(SELECT 1 FROM visible) THEN NULL::text"
        " WHEN (SELECT mixed FROM flags) THEN COALESCE((SELECT json_agg(data"
        " ORDER BY created_at DESC,id DESC)::text FROM mixed_rows),'[]')"
        " ELSE COALESCE((SELECT json_agg(data ORDER BY source_order,created_at DESC,id DESC)::text"
        " FROM combined),'[]') END";
    char query[12000];
    char limit_text[32];
    const char *parameters[2];
    bool not_found = false;
    int length;

    if (database == NULL || task_id == NULL || payload == NULL || limit < 1 || limit > 500) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish job lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    length = snprintf(query, sizeof(query), "%s%s%s%s%s",
                      query_part_one, query_part_two, query_part_social,
                      query_part_history, query_part_three);
    if (length < 0 || (size_t)length >= sizeof(query)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish job query exceeds its limit");
        return VR_TASK_READ_ERROR;
    }
    length = snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(limit_text)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish job limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    parameters[0] = task_id;
    parameters[1] = limit_text;
    if (!query_one_json(database, query, 2, parameters, true,
                        payload, &not_found, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (not_found) {
        vr_error_clear(error);
        return VR_TASK_READ_NOT_FOUND;
    }
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}

/* Rust str::trim uses the Unicode White_Space property, exactly these
 * 25 code points. PostgreSQL [[:space:]] is locale-dependent; btrim
 * with an explicit UTF-8 character set also preserves internal spaces. */
#define VR_BATCH_TRIM(expr) "btrim(" expr ",U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')"

static vr_task_read_status read_publish_batches(vr_db_pool *database,
                                                const char *task_id,
                                                const char *batch_id,
                                                long long limit,
                                                vr_json_payload *payload,
                                                vr_error *error) {
    static const char query_part_one[] =
        "WITH visible AS (SELECT id FROM tasks WHERE id=$1::uuid),"
        " batches AS (SELECT b.id,b.task_id,b.state,b.expected_targets,b.outcomes_json,"
        " b.cleanup_enqueued_at,b.finished_at,b.created_at,b.updated_at"
        " FROM publish_batches b WHERE b.task_id=$1::uuid"
        " AND ($3::uuid IS NULL OR b.id=$3::uuid)"
        " ORDER BY b.created_at DESC,b.id DESC LIMIT $2::bigint),"
        " raw_jobs AS (SELECT DISTINCT ON (p.batch_id,p.platform,p.account_id)"
        " p.batch_id,p.platform || ':' || COALESCE(p.account_id::text,'default') AS outcome_key,"
        " p.id,p.state::text AS state,p.response_json"
        " FROM publish_jobs p JOIN batches b ON b.id=p.batch_id AND b.task_id=p.task_id"
        " ORDER BY p.batch_id,p.platform,p.account_id,p.updated_at DESC,p.created_at DESC,p.id DESC),"
        " messages AS (SELECT j.batch_id,j.outcome_key,j.id,j.state,"
        " CASE WHEN jsonb_typeof(j.response_json)='object' THEN COALESCE("
        " CASE WHEN jsonb_typeof(j.response_json->'error')='string'"
        " THEN NULLIF(" VR_BATCH_TRIM("j.response_json->>'error'") ",'') END,"
        " CASE WHEN jsonb_typeof(j.response_json->'message')='string'"
        " THEN NULLIF(" VR_BATCH_TRIM("j.response_json->>'message'") ",'') END,"
        " CASE WHEN jsonb_typeof(j.response_json->'detail')='string'"
        " THEN NULLIF(" VR_BATCH_TRIM("j.response_json->>'detail'") ",'') END";
    static const char query_part_extras[] =
        " ) ELSE NULL END AS message,"
        " CASE WHEN jsonb_typeof(j.response_json)='object' THEN array_remove(ARRAY["
        " CASE WHEN jsonb_typeof(j.response_json->'code') IN ('string','number')"
        " AND NULLIF(" VR_BATCH_TRIM("j.response_json->>'code'") ",'')"
        " IS NOT NULL AND " VR_BATCH_TRIM("j.response_json->>'code'") "<>'0'"
        " THEN 'code=' || " VR_BATCH_TRIM("j.response_json->>'code'") " END,"
        " CASE WHEN jsonb_typeof(j.response_json->'status_code') IN ('string','number')"
        " AND NULLIF(" VR_BATCH_TRIM("j.response_json->>'status_code'") ",'')"
        " IS NOT NULL AND " VR_BATCH_TRIM("j.response_json->>'status_code'") "<>'0'"
        " THEN 'status_code=' || " VR_BATCH_TRIM("j.response_json->>'status_code'") " END,"
        " CASE WHEN jsonb_typeof(j.response_json->'v_voucher') IN ('string','number')"
        " AND NULLIF(" VR_BATCH_TRIM("j.response_json->>'v_voucher'") ",'')"
        " IS NOT NULL AND " VR_BATCH_TRIM("j.response_json->>'v_voucher'") "<>'0'"
        " THEN 'v_voucher=' || " VR_BATCH_TRIM("j.response_json->>'v_voucher'") " END"
        " ]::text[],NULL::text) ELSE ARRAY[]::text[] END AS extras"
        " FROM raw_jobs j),"
        " job_outcomes AS (SELECT batch_id,jsonb_object_agg(outcome_key,jsonb_build_object("
        " 'state',state,'detail',CASE WHEN message IS NULL THEN NULL"
        " WHEN cardinality(extras)=0 THEN CASE WHEN char_length(message)>500"
        " THEN left(message,499) || '…' ELSE message END"
        " ELSE CASE WHEN char_length(message || ' (' || array_to_string(extras,', ') || ')')>500"
        " THEN left(message || ' (' || array_to_string(extras,', ') || ')',499) || '…'"
        " ELSE message || ' (' || array_to_string(extras,', ') || ')' END END,'job_id',id)) AS outcomes"
        " FROM messages GROUP BY batch_id)";
    static const char query_part_two[] =
        " , receipts AS (SELECT b.created_at,b.id,jsonb_build_object('id',b.id,'task_id',b.task_id,"
        " 'state',b.state,'expected_targets',b.expected_targets,'outcomes',"
        " (CASE WHEN jsonb_typeof(b.outcomes_json)='object' THEN b.outcomes_json"
        " ELSE '{}'::jsonb END) || COALESCE(j.outcomes,'{}'::jsonb),"
        " 'cleanup_enqueued_at'," VR_UTC_TIMESTAMP("b.cleanup_enqueued_at") ",'finished_at',"
        VR_UTC_TIMESTAMP("b.finished_at") ",'created_at'," VR_UTC_TIMESTAMP("b.created_at")
        ",'updated_at'," VR_UTC_TIMESTAMP("b.updated_at") ") AS data"
        " FROM batches b LEFT JOIN job_outcomes j ON j.batch_id=b.id)"
        " SELECT CASE WHEN NOT EXISTS(SELECT 1 FROM visible) THEN NULL::text"
        " WHEN $3::uuid IS NOT NULL THEN (SELECT data::text FROM receipts)"
        " ELSE COALESCE((SELECT jsonb_agg(data ORDER BY created_at DESC,id DESC)::text FROM receipts),'[]') END,"
        " EXISTS(SELECT 1 FROM visible)";
    char query[sizeof(query_part_one) + sizeof(query_part_extras) + sizeof(query_part_two) - 2U];
    char limit_text[32];
    const char *parameters[] = {task_id, limit_text, batch_id};
    vr_db_result *result = NULL;
    int length;

    if (database == NULL || task_id == NULL || payload == NULL || limit < 1 || limit > 100) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish batch lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    memcpy(query, query_part_one, sizeof(query_part_one) - 1U);
    memcpy(query + sizeof(query_part_one) - 1U, query_part_extras, sizeof(query_part_extras) - 1U);
    memcpy(query + sizeof(query_part_one) + sizeof(query_part_extras) - 2U,
           query_part_two, sizeof(query_part_two));
    length = snprintf(limit_text, sizeof(limit_text), "%lld", limit);
    if (length < 0 || (size_t)length >= sizeof(limit_text)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish batch limit serialization failed");
        return VR_TASK_READ_ERROR;
    }
    if (!vr_db_query_prepared(database, query, 3, parameters, &result, error)) {
        return VR_TASK_READ_ERROR;
    }
    vr_task_read_status status = VR_TASK_READ_ERROR;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unexpected publish batch result");
    } else if (vr_db_result_is_null(result, 0U, 0U)) {
        const char *task_exists = vr_db_result_value(result, 0U, 1U, NULL);
        status = task_exists != NULL && strcmp(task_exists, "t") == 0
            ? VR_TASK_READ_ITEM_NOT_FOUND : VR_TASK_READ_NOT_FOUND;
        vr_error_clear(error);
    } else if (copy_result_json(result, 0U, 0U, payload, error)) {
        status = VR_TASK_READ_OK;
        vr_error_clear(error);
    }
    vr_db_result_free(result);
    return status;
}

vr_task_read_status vr_task_publish_batches_json(vr_db_pool *database,
                                                 const char *task_id,
                                                 long long limit,
                                                 vr_json_payload *payload,
                                                 vr_error *error) {
    return read_publish_batches(database, task_id, NULL, limit, payload, error);
}

vr_task_read_status vr_task_publish_batch_json(vr_db_pool *database,
                                               const char *task_id,
                                               const char *batch_id,
                                               vr_json_payload *payload,
                                               vr_error *error) {
    if (batch_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish batch ID is required");
        return VR_TASK_READ_ERROR;
    }
    return read_publish_batches(database, task_id, batch_id, 1, payload, error);
}

#undef VR_BATCH_TRIM

vr_task_read_status vr_task_publish_meta_json(vr_db_pool *database,
                                              const char *storage_root,
                                              const char *task_id,
                                              vr_json_payload *payload,
                                              vr_error *error) {
    static const char task_exists_query[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)";
    static const char saved_meta_query[] =
        "SELECT value_json::text FROM vr2_publish_meta WHERE task_id=$1::uuid";
    char storage_key[64];
    char normalized_task_id[37];
    const char *parameters[1];
    vr_db_result *result = NULL;
    char *file_bytes = NULL;
    size_t file_length = 0U;
    vr_json_document *document = NULL;
    bool file_missing;
    int length;
    size_t index;

    if (database == NULL || storage_root == NULL || task_id == NULL || payload == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish metadata lookup");
        return VR_TASK_READ_ERROR;
    }
    memset(payload, 0, sizeof(*payload));
    parameters[0] = task_id;
    if (!vr_db_query_prepared(database, task_exists_query, 1, parameters, &result, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "task visibility query returned no row");
        return VR_TASK_READ_ERROR;
    }
    {
        const char *exists = vr_db_result_value(result, 0U, 0U, NULL);
        const bool found = exists != NULL && strcmp(exists, "t") == 0;
        vr_db_result_free(result);
        if (!found) {
            vr_error_clear(error);
            return VR_TASK_READ_NOT_FOUND;
        }
    }

    if (strlen(task_id) != 36U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task id for publish metadata");
        return VR_TASK_READ_ERROR;
    }
    for (index = 0U; index < 36U; ++index) {
        const char byte = task_id[index];
        normalized_task_id[index] = byte >= 'A' && byte <= 'F'
            ? (char)(byte - 'A' + 'a') : byte;
    }
    normalized_task_id[36] = '\0';
    length = snprintf(storage_key, sizeof(storage_key), "meta/%s/publish_meta.json",
                      normalized_task_id);
    if (length < 0 || (size_t)length >= sizeof(storage_key)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task id for publish metadata");
        return VR_TASK_READ_ERROR;
    }
    file_missing = !vr_storage_read_file(storage_root, storage_key, 64U * 1024U,
                                         &file_bytes, &file_length, error) &&
                   error != NULL && error->code == VR_ERROR_NOT_FOUND;
    if (file_bytes != NULL) {
        if (!vr_json_parse(file_bytes, file_length, 64U * 1024U, &document, error)) {
            free(file_bytes);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "original publish metadata corrupt");
            return VR_TASK_READ_ERROR;
        }
        free(file_bytes);
        if (!vr_json_root_is_object(document)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "original publish metadata is not an object");
            return VR_TASK_READ_ERROR;
        }
        if (!vr_json_write(document, &payload->data, &payload->length, error)) {
            vr_json_document_free(document);
            return VR_TASK_READ_ERROR;
        }
        vr_json_document_free(document);
        vr_error_clear(error);
        return VR_TASK_READ_OK;
    }
    if (!file_missing) {
        return VR_TASK_READ_ERROR;
    }

    if (!vr_db_query_prepared(database, saved_meta_query, 1, parameters, &result, error)) {
        return VR_TASK_READ_ERROR;
    }
    if (vr_db_result_rows(result) == 0U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_clear(error);
        return VR_TASK_READ_ITEM_NOT_FOUND;
    }
    if (!copy_result_json(result, 0U, 0U, payload, error)) {
        vr_db_result_free(result);
        return VR_TASK_READ_ERROR;
    }
    vr_db_result_free(result);
    vr_error_clear(error);
    return VR_TASK_READ_OK;
}
