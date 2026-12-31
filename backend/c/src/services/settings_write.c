#define _POSIX_C_SOURCE 200809L

#include "videoroll/settings_write.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/settings_read.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VR_SETTINGS_JSON_LIMIT (4U * 1024U * 1024U)

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width, uint32_t *codepoint) {
    const unsigned char first = text[0];
    size_t needed;
    uint32_t value;
    size_t index;

    if (remaining == 0U) return false;
    if (first < 0x80U) {
        *width = 1U;
        *codepoint = first;
        return true;
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        needed = 2U;
        value = (uint32_t)(first & 0x1FU);
    } else if (first >= 0xE0U && first <= 0xEFU) {
        needed = 3U;
        value = (uint32_t)(first & 0x0FU);
    } else if (first >= 0xF0U && first <= 0xF4U) {
        needed = 4U;
        value = (uint32_t)(first & 0x07U);
    } else {
        return false;
    }
    if (remaining < needed) return false;
    for (index = 1U; index < needed; ++index) {
        if ((text[index] & 0xC0U) != 0x80U) return false;
        value = (value << 6U) | (uint32_t)(text[index] & 0x3FU);
    }
    if ((needed == 3U && value < 0x800U) ||
        (needed == 4U && value < 0x10000U) ||
        (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
        return false;
    }
    *width = needed;
    *codepoint = value;
    return true;
}

static bool unicode_whitespace(uint32_t codepoint) {
    return (codepoint >= 0x09U && codepoint <= 0x0DU) || codepoint == 0x20U ||
           codepoint == 0x85U || codepoint == 0xA0U || codepoint == 0x1680U ||
           (codepoint >= 0x2000U && codepoint <= 0x200AU) ||
           codepoint == 0x2028U || codepoint == 0x2029U || codepoint == 0x202FU ||
           codepoint == 0x205FU || codepoint == 0x3000U;
}

static bool trim_token(const char *input, size_t input_length,
                       char **output, size_t *output_length,
                       size_t *character_count) {
    size_t cursor = 0U;
    size_t first = 0U;
    size_t last = 0U;
    size_t span_count = 0U;
    size_t trimmed_count = 0U;
    bool started = false;
    bool valid = true;
    char *copy;

    *output = NULL;
    *output_length = 0U;
    *character_count = 0U;
    while (cursor < input_length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        const bool whitespace = decode_utf8((const unsigned char *)input + cursor,
                                            input_length - cursor,
                                            &width, &codepoint) &&
                                unicode_whitespace(codepoint);
        if (width == 0U) {
            if (!decode_utf8((const unsigned char *)input + cursor,
                             input_length - cursor, &width, &codepoint)) {
                valid = false;
                break;
            }
        }
        if (!whitespace) {
            if (!started) {
                first = cursor;
                started = true;
                span_count = 0U;
            }
            last = cursor + width;
        }
        if (started) {
            ++span_count;
            if (!whitespace) trimmed_count = span_count;
        }
        cursor += width;
    }
    if (!valid) return false;
    if (!started) return true;
    copy = malloc(last - first + 1U);
    if (copy == NULL) return false;
    memcpy(copy, input + first, last - first);
    copy[last - first] = '\0';
    *output = copy;
    *output_length = last - first;
    *character_count = trimmed_count;
    return true;
}

static bool make_timestamp(char output[40]) {
    struct timespec now;
    struct tm utc;
    size_t base_length;
    long fraction;
    int digits;
    int length;

    if (clock_gettime(CLOCK_REALTIME, &now) != 0 ||
        gmtime_r(&now.tv_sec, &utc) == NULL) {
        return false;
    }
    base_length = strftime(output, 40U, "%Y-%m-%dT%H:%M:%S", &utc);
    if (base_length != 19U) return false;
    if (now.tv_nsec == 0L) {
        length = snprintf(output + base_length, 40U - base_length, "+00:00");
    } else if (now.tv_nsec % 1000000L == 0L) {
        digits = 3;
        fraction = now.tv_nsec / 1000000L;
        length = snprintf(output + base_length, 40U - base_length,
                          ".%0*ld+00:00", digits, fraction);
    } else if (now.tv_nsec % 1000L == 0L) {
        digits = 6;
        fraction = now.tv_nsec / 1000L;
        length = snprintf(output + base_length, 40U - base_length,
                          ".%0*ld+00:00", digits, fraction);
    } else {
        digits = 9;
        fraction = now.tv_nsec;
        length = snprintf(output + base_length, 40U - base_length,
                          ".%0*ld+00:00", digits, fraction);
    }
    return length > 0 && (size_t)length < 40U - base_length;
}

static bool copy_result_json(vr_db_result *result, char **json,
                             size_t *json_length, vr_error *error) {
    const char *raw;
    size_t length = 0U;
    char *copy;

    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings query returned no row");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > VR_SETTINGS_JSON_LIMIT) {
        vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings response exceeds the limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy remote API settings response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

bool vr_settings_remote_api_update_json(vr_db_pool *database,
                                        bool token_changed,
                                        const char *token,
                                        size_t token_length,
                                        char **json,
                                        size_t *json_length,
                                        vr_error *error) {
    static const char lock_query[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('app.settings:remote.api',0))";
    static const char insert_query[] =
        "INSERT INTO app_settings(key,value_json,version)"
        " VALUES('remote.api','{}'::jsonb,1) ON CONFLICT(key) DO NOTHING";
    static const char select_query[] =
        "SELECT value_json::text FROM app_settings WHERE key='remote.api' FOR UPDATE";
    static const char update_query[] =
        "UPDATE app_settings SET value_json=$1::jsonb,version=version+1,updated_at=now()"
        " WHERE key='remote.api'";
    static const char public_query[] =
        "SELECT jsonb_build_object('token_set',CASE"
        " WHEN jsonb_typeof(value_json->'token_hash')='string' THEN COALESCE(NULLIF("
        " regexp_replace(value_json->>'token_hash','^[[:space:]]+|[[:space:]]+$','','g'),''),'')<>''"
        " ELSE false END,'token_updated_at',CASE"
        " WHEN jsonb_typeof(value_json->'token_updated_at')='string'"
        " AND value_json->>'token_updated_at'<>'' THEN value_json->>'token_updated_at' ELSE NULL END,"
        " 'endpoint_path','/remote/auto/youtube','http_method','POST',"
        " 'authorization_header','Authorization','idempotency_header','Idempotency-Key')::text"
        " FROM (SELECT $1::jsonb AS value_json) settings";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_json_document *stored_document = NULL;
    char *normalized = NULL;
    size_t normalized_length = 0U;
    size_t token_characters = 0U;
    char token_hash[128] = {0};
    unsigned char salt[16] = {0};
    unsigned char digest[32] = {0};
    char salt_text[32] = {0};
    char digest_text[48] = {0};
    size_t salt_text_length = 0U;
    size_t digest_text_length = 0U;
    char updated_at[40] = {0};
    char *stored_json = NULL;
    size_t stored_json_length = 0U;
    char *response_json = NULL;
    size_t response_json_length = 0U;
    bool transaction_active = false;
    bool succeeded = false;
    int written;

    if (database == NULL || json == NULL || json_length == NULL ||
        (token == NULL && token_length != 0U)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid remote API settings update");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);

    if (token_changed) {
        if (!trim_token(token == NULL ? "" : token, token_length,
                        &normalized, &normalized_length, &token_characters)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "remote API token must contain 8–512 characters");
            goto done;
        }
        if (token_characters != 0U &&
            (token_characters < 8U || token_characters > 512U)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "remote API token must contain 8–512 characters");
            goto done;
        }
        if (token_characters != 0U) {
            if (!vr_crypto_random_bytes(salt, sizeof(salt))) {
                vr_error_set(error, VR_ERROR_INTERNAL, "unable to generate remote API token salt");
                goto done;
            }
            salt[6] = (unsigned char)((salt[6] & 0x0FU) | 0x40U);
            salt[8] = (unsigned char)((salt[8] & 0x3FU) | 0x80U);
            if (!vr_crypto_pbkdf2_sha256(normalized, normalized_length,
                                         salt, sizeof(salt), 200000U,
                                         digest, sizeof(digest)) ||
                !vr_crypto_base64url_encode(salt, sizeof(salt), salt_text,
                                            sizeof(salt_text), &salt_text_length) ||
                !vr_crypto_base64url_encode(digest, sizeof(digest), digest_text,
                                            sizeof(digest_text), &digest_text_length) ||
                !make_timestamp(updated_at)) {
                vr_error_set(error, VR_ERROR_INTERNAL, "unable to encode remote API token");
                goto done;
            }
            written = snprintf(token_hash, sizeof(token_hash),
                               "pbkdf2_sha256$200000$%.*s$%.*s",
                               (int)salt_text_length, salt_text,
                               (int)digest_text_length, digest_text);
            if (written < 0 || (size_t)written >= sizeof(token_hash)) {
                vr_error_set(error, VR_ERROR_INTERNAL, "remote API token hash exceeds its limit");
                goto done;
            }
        }
    }

    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    transaction_active = true;
    if (!vr_db_transaction_query(transaction, lock_query, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, insert_query, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, select_query, 0, NULL, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings row is missing");
        goto done;
    }
    {
        const char *stored = vr_db_result_value(result, 0U, 0U, &stored_json_length);
        if (stored == NULL || stored_json_length > VR_SETTINGS_JSON_LIMIT ||
            !vr_json_parse(stored, stored_json_length, VR_SETTINGS_JSON_LIMIT,
                           &stored_document, error)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings JSON is unreadable");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_json_root_is_object(stored_document)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "remote API settings are not a JSON object");
        goto done;
    }
    if (token_changed) {
        bool changed;
        if (token_characters == 0U) {
            changed = vr_json_object_remove(stored_document, "token_hash", error) &&
                      vr_json_object_remove(stored_document, "token_updated_at", error);
        } else {
            changed = vr_json_object_set_string(stored_document, "token_hash",
                                                token_hash, strlen(token_hash), error) &&
                      vr_json_object_set_string(stored_document, "token_updated_at",
                                                updated_at, strlen(updated_at), error);
        }
        if (!changed) goto done;
    }
    if (!vr_json_write(stored_document, &stored_json, &stored_json_length, error)) goto done;
    if (token_changed) {
        const char *parameters[1] = {stored_json};
        if (!vr_db_transaction_query(transaction, update_query, 1,
                                     parameters, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
    {
        const char *parameters[1] = {stored_json};
        if (!vr_db_transaction_query(transaction, public_query, 1,
                                     parameters, &result, error)) goto done;
    }
    if (!copy_result_json(result, &response_json, &response_json_length, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        transaction_active = false;
        goto done;
    }
    transaction = NULL;
    transaction_active = false;
    *json = response_json;
    *json_length = response_json_length;
    response_json = NULL;
    succeeded = true;

done:
    vr_db_result_free(result);
    if (transaction_active) vr_db_transaction_rollback(transaction);
    vr_json_document_free(stored_document);
    if (normalized != NULL) {
        vr_crypto_clear(normalized, normalized_length);
        free(normalized);
    }
    if (stored_json != NULL) {
        vr_crypto_clear(stored_json, stored_json_length);
        free(stored_json);
    }
    if (response_json != NULL) free(response_json);
    vr_crypto_clear(token_hash, sizeof(token_hash));
    vr_crypto_clear(salt, sizeof(salt));
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(salt_text, sizeof(salt_text));
    vr_crypto_clear(digest_text, sizeof(digest_text));
    vr_crypto_clear(updated_at, sizeof(updated_at));
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

bool vr_settings_storage_update_json(vr_db_pool *database,
                                     bool asset_ttl_days_changed,
                                     int64_t asset_ttl_days,
                                     char **json,
                                     size_t *json_length,
                                     vr_error *error) {
    static const char update_query[] =
        "INSERT INTO app_settings(key,value_json,version)"
        " VALUES('storage.retention',$1::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,"
        " version=app_settings.version+1,updated_at=now()";
    char value_json[64];
    const char *parameters[1];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    int length;

    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage settings update");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);
    if (asset_ttl_days_changed) {
        if (asset_ttl_days < 0) asset_ttl_days = 0;
        if (asset_ttl_days > 3650) asset_ttl_days = 3650;
        length = snprintf(value_json, sizeof(value_json),
                          "{\"asset_ttl_days\":%lld}",
                          (long long)asset_ttl_days);
        if (length < 0 || (size_t)length >= sizeof(value_json)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "storage settings serialization failed");
            return false;
        }
        parameters[0] = value_json;
        if (!vr_db_transaction_begin(database, &transaction, error)) {
            return false;
        }
        const bool bounded = vr_db_transaction_query(transaction,
            "SELECT set_config('lock_timeout','1s',true),set_config('statement_timeout','3s',true)",
            0, NULL, &result, error);
        vr_db_result_free(result);
        result = NULL;
        if (!bounded || !vr_db_transaction_query(transaction, update_query, 1, parameters, &result, error)) {
            vr_db_transaction_rollback(transaction);
            return false;
        }
        vr_db_result_free(result);
        if (!vr_db_transaction_commit(transaction, error)) {
            return false;
        }
    }
    return vr_settings_storage_json(database, false, false, false, 0U,
                                    json, json_length, error);
}
