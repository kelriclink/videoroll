#define _POSIX_C_SOURCE 200809L

#include "videoroll/task_create.h"

#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/task_read.h"
#include "videoroll/youtube_sources.h"

#include <curl/curl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/utf8.h>

#define VR_TASK_CREATE_MAX_BODY (2U * 1024U * 1024U)

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    switch (error->code) {
    case VR_ERROR_INVALID_ARGUMENT: return 400;
    case VR_ERROR_NOT_FOUND: return 404;
    case VR_ERROR_CONFLICT:
    case VR_ERROR_LOCK_BUSY: return 409;
    case VR_ERROR_UNAVAILABLE: return 503;
    default: return 500;
    }
}

static bool string_equals(const char *text, size_t length, const char *expected) {
    const size_t expected_length = strlen(expected);
    return text != NULL && length == expected_length &&
           memcmp(text, expected, length) == 0;
}

static bool optional_string(const vr_json_document *document, const char *key,
                            const char **text, size_t *length,
                            vr_error *error) {
    vr_json_value value;
    *text = NULL;
    *length = 0U;
    if (!vr_json_object_has(document, key) ||
        vr_json_object_is_null(document, key)) return true;
    value = vr_json_object_get_value(document, vr_json_root_value(document), key);
    if (value == NULL || !vr_json_value_is_string(document, value, text, length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "%s must be a string or null", key);
        return false;
    }
    return true;
}

static char *copy_text(const char *text, size_t length) {
    char *copy;
    if (text == NULL || length == SIZE_MAX) return NULL;
    copy = malloc(length + 1U);
    if (copy == NULL) return NULL;
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static bool utf8_character_count(const char *text, size_t length,
                                 size_t *characters) {
    int32_t offset = 0;
    size_t count = 0U;
    if (text == NULL || characters == NULL || length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        ++count;
    }
    *characters = count;
    return true;
}

static bool verify_proof_url(const char *value, size_t length, char **output,
                             vr_error *error) {
    size_t trim_start = 0U;
    size_t trim_length = 0U;
    char *copy = NULL;
    CURLU *url = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *username = NULL;
    char *password = NULL;
    CURLUcode code;
    bool valid = false;
    *output = NULL;
    if (value == NULL) return true;
    if (!vr_management_trim_unicode_space(value, length, &trim_start, &trim_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        return false;
    }
    if (trim_length == 0U) return true;
    if (length > 2048U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "proof URL too long");
        return false;
    }
    if (memchr(value, '\0', length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        return false;
    }
    copy = copy_text(value, length);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy proof URL");
        return false;
    }
    if (!vr_curl_runtime_init(error)) goto done;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse proof URL");
        goto done;
    }
    if (curl_url_set(url, CURLUPART_URL, copy, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK ||
        host == NULL || host[0] == '\0') {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    if (strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    code = curl_url_get(url, CURLUPART_USER, &username, 0U);
    if (code == CURLUE_OK && username != NULL && username[0] != '\0') {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    if (code != CURLUE_OK && code != CURLUE_NO_USER) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    code = curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (code != CURLUE_NO_PASSWORD) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    *output = copy;
    copy = NULL;
    valid = true;
    vr_error_clear(error);
done:
    free(copy);
    curl_free(scheme);
    curl_free(host);
    curl_free(username);
    curl_free(password);
    if (url != NULL) curl_url_cleanup(url);
    return valid;
}

static bool new_uuid(char output[37], vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t cursor = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create task ID");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (size_t index = 0U; index < sizeof(bytes); ++index) {
        if (index == 4U || index == 6U || index == 8U || index == 10U)
            output[cursor++] = '-';
        output[cursor++] = digits[bytes[index] >> 4U];
        output[cursor++] = digits[bytes[index] & 0x0fU];
    }
    output[cursor] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool execute(vr_db_transaction *transaction, const char *sql,
                    int count, const char *const parameters[], vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, count, parameters,
                                 &result, error)) return false;
    vr_db_result_free(result);
    return true;
}

static bool task_is_rust_owned(vr_db_pool *database, const char *task_id,
                               bool *owned, vr_error *error) {
    static const char query[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust')";
    const char *parameters[1] = {task_id};
    vr_db_result *result = NULL;
    const char *value;
    size_t length = 0U;
    bool okay = false;
    *owned = false;
    if (!vr_db_query_params(database, query, 1, parameters, &result, error)) return false;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task ownership lookup returned an invalid result");
        goto done;
    }
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || length != 1U || (value[0] != 't' && value[0] != 'f')) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task ownership lookup returned an invalid value");
        goto done;
    }
    *owned = value[0] == 't';
    okay = true;
done:
    vr_db_result_free(result);
    return okay;
}

static int read_created_task(vr_db_pool *database, const char *task_id,
                             unsigned int response_status,
                             vr_json_payload *payload, vr_error *error) {
    const vr_task_read_status status = vr_task_get_visible_json(
        database, task_id, payload, error);
    if (status != VR_TASK_READ_OK) {
        if (status == VR_TASK_READ_NOT_FOUND)
            vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        return error_status(error);
    }
    vr_error_clear(error);
    return (int)response_status;
}

int vr_task_create_json(vr_db_pool *database, const char *storage_root,
                        const char *body, size_t body_length,
                        vr_json_payload *payload, vr_error *error) {
    static const char local_insert_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,source_proof_url,"
        "status,priority,created_by,origin_kind,retry_count) "
        "VALUES($1::uuid,'local'::source_type,NULL,$2::source_license,$3,"
        "'created'::task_status,$4::integer,$5,'v2_local_upload',0)";
    static const char local_owner_sql[] =
        "UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' "
        "WHERE id=$1::uuid";
    static const char update_proof_sql[] =
        "UPDATE tasks SET source_proof_url=$1 WHERE id=$2::uuid";
    vr_json_document *document = NULL;
    const char *source_type = NULL;
    size_t source_type_length = 0U;
    const char *source_url = NULL;
    size_t source_url_length = 0U;
    const char *source_license = "own";
    size_t source_license_length = 3U;
    const char *proof_text = NULL;
    size_t proof_length = 0U;
    const char *created_by_text = NULL;
    size_t created_by_length = 0U;
    char license[11];
    char priority_text[16];
    char task_id[37];
    char video_id[12];
    char *proof = NULL;
    char *url_copy = NULL;
    char *created_by = NULL;
    int64_t priority_value = 0;
    int priority = 0;
    size_t created_by_characters = 0U;
    bool deduped = false;
    bool owned = false;
    bool is_local;
    bool is_youtube;
    vr_db_result *proof_result = NULL;
    vr_db_transaction *transaction = NULL;
    bool succeeded = false;
    int response_status = 500;

    if (error != NULL) vr_error_clear(error);
    if (payload != NULL) memset(payload, 0, sizeof(*payload));
    if (database == NULL || storage_root == NULL || body == NULL ||
        payload == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task creation request");
        return 400;
    }
    (void)storage_root;
    if (!vr_json_parse(body, body_length, VR_TASK_CREATE_MAX_BODY,
                       &document, error)) goto done;
    if (!vr_json_root_is_object(document)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "request body must be a JSON object");
        goto done;
    }
    if (!vr_json_object_string(document, "source_type", &source_type,
                               &source_type_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_type must be a string");
        goto done;
    }
    if (!optional_string(document, "source_url", &source_url,
                         &source_url_length, error) ||
        !optional_string(document, "source_proof_url", &proof_text,
                         &proof_length, error) ||
        !optional_string(document, "created_by", &created_by_text,
                         &created_by_length, error)) goto done;
    if (vr_json_object_has(document, "source_license")) {
        if (vr_json_object_is_null(document, "source_license") ||
            !vr_json_object_string(document, "source_license", &source_license,
                                   &source_license_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "source_license must be a string");
            goto done;
        }
    }
    if (vr_json_object_has(document, "priority") &&
        !vr_json_object_is_null(document, "priority")) {
        const vr_json_value value = vr_json_object_get_value(
            document, vr_json_root_value(document), "priority");
        if (value == NULL || !vr_json_value_i64(document, value, &priority_value) ||
            priority_value < INT32_MIN || priority_value > INT32_MAX) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "priority must be a 32-bit integer");
            goto done;
        }
    }
    if (source_license_length >= sizeof(license) ||
        memchr(source_license, '\0', source_license_length) != NULL ||
        !(string_equals(source_license, source_license_length, "own") ||
          string_equals(source_license, source_license_length, "authorized") ||
          string_equals(source_license, source_license_length, "cc") ||
          string_equals(source_license, source_license_length, "unknown"))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid source license");
        goto done;
    }
    memcpy(license, source_license, source_license_length);
    license[source_license_length] = '\0';
    if (!verify_proof_url(proof_text, proof_length, &proof, error)) goto done;
    if (priority_value < -100) priority = -100;
    else if (priority_value > 100) priority = 100;
    else priority = (int)priority_value;
    if (created_by_text != NULL) {
        if (!utf8_character_count(created_by_text, created_by_length,
                                  &created_by_characters)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "created_by must be valid UTF-8");
            goto done;
        }
        if (created_by_characters > 128U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "created_by too long");
            goto done;
        }
        if (memchr(created_by_text, '\0', created_by_length) != NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "created_by must be valid UTF-8");
            goto done;
        }
        created_by = copy_text(created_by_text, created_by_length);
        if (created_by == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy created_by");
            goto done;
        }
    }
    is_local = string_equals(source_type, source_type_length, "local");
    is_youtube = string_equals(source_type, source_type_length, "youtube");
    if (!is_local && !is_youtube) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "native V1 TaskCreate supports only local and YouTube sources");
        goto done;
    }
    (void)snprintf(priority_text, sizeof(priority_text), "%d", priority);
    if (is_local) {
        size_t trim_start = 0U;
        size_t trim_length = 0U;
        const char *created_by_value = created_by == NULL ? "web" : created_by;
        if (source_url != NULL) {
            if (memchr(source_url, '\0', source_url_length) != NULL ||
                !vr_management_trim_unicode_space(source_url, source_url_length,
                                                  &trim_start, &trim_length)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "local upload source URL must be empty");
                goto done;
            }
            if (trim_length > 0U) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "local upload source URL must be empty");
                goto done;
            }
        }
        if (!new_uuid(task_id, error) ||
            !vr_db_transaction_begin(database, &transaction, error)) goto done;
        const char *parameters[5] = {
            task_id, license, proof, priority_text, created_by_value
        };
        if (!execute(transaction, local_insert_sql, 5, parameters, error) ||
            !execute(transaction, local_owner_sql, 1,
                     (const char *const[]){task_id}, error)) goto done;
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        response_status = 201;
    } else {
        if (source_url == NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source URL missing");
            goto done;
        }
        if (memchr(source_url, '\0', source_url_length) != NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
            goto done;
        }
        url_copy = copy_text(source_url, source_url_length);
        if (url_copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source URL");
            goto done;
        }
        if (!vr_youtube_video_id_from_url(url_copy, video_id, error) ||
            !vr_youtube_ingest_create_task(database, video_id, license, priority,
                                           task_id, &deduped, error)) goto done;
        if (deduped) {
            if (!task_is_rust_owned(database, task_id, &owned, error)) goto done;
            if (!owned) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "source belongs to an existing V1 task");
                goto done;
            }
        } else if (proof != NULL) {
            if (!vr_db_query_params(database, update_proof_sql, 2,
                    (const char *const[]){proof, task_id},
                    &proof_result, error)) goto done;
            vr_db_result_free(proof_result);
            proof_result = NULL;
        }
        response_status = deduped ? 200 : 201;
    }
    if (read_created_task(database, task_id, (unsigned int)response_status,
                          payload, error) < 200) goto done;
    succeeded = true;
done:
    vr_db_result_free(proof_result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    free(proof);
    free(url_copy);
    free(created_by);
    vr_json_document_free(document);
    if (!succeeded) {
        vr_json_payload_clear(payload);
        return error_status(error);
    }
    return response_status;
}
