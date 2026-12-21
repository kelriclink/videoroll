#define _POSIX_C_SOURCE 200809L

#include "videoroll/publish_review.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/settings_review.h"
#include "videoroll/storage.h"
#include "videoroll/task_read.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_REVIEW_SUBTITLE_MAX (64U * 1024U * 1024U)
#define VR_REVIEW_FINGERPRINT_JSON_MAX (128U * 1024U * 1024U)

static bool valid_utf8(const char *text, size_t length) {
    int32_t offset = 0;
    if (text == NULL || length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        UChar32 character;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, character);
        if (character < 0) return false;
    }
    return true;
}

static bool line_all_numeric(const char *text, size_t length) {
    size_t offset = 0U;
    if (length == 0U) return false;
    while (offset < length) {
        UChar32 character;
        int32_t next = (int32_t)offset;
        U8_NEXT((const uint8_t *)text, next, (int32_t)length, character);
        if (character < 0 || u_getNumericValue(character) == U_NO_NUMERIC_VALUE) return false;
        offset = (size_t)next;
    }
    return true;
}

static bool contains_arrow(const char *text, size_t length) {
    size_t offset;
    for (offset = 0U; offset + 3U <= length; ++offset) {
        if (text[offset] == '-' && text[offset + 1U] == '-' && text[offset + 2U] == '>')
            return true;
    }
    return false;
}

static bool append_line_text(const char *line, size_t length, char *output,
                             size_t output_capacity, size_t *output_length) {
    size_t offset = 0U;
    while (offset < length) {
        const char byte = line[offset];
        if (byte == '\\' && offset + 1U < length &&
            (line[offset + 1U] == 'N' || line[offset + 1U] == 'n')) {
            if (*output_length >= output_capacity) return false;
            output[(*output_length)++] = ' ';
            offset += 2U;
            continue;
        }
        if ((byte == '{' || byte == '<')) {
            const char close = byte == '{' ? '}' : '>';
            const char *closing = memchr(line + offset + 1U, close, length - offset - 1U);
            if (closing != NULL) {
                const size_t inner_length = (size_t)(closing - (line + offset + 1U));
                const bool removable = byte == '<' ? inner_length != 0U
                    : memchr(line + offset + 1U, '{', inner_length) == NULL;
                if (removable) {
                    offset = (size_t)(closing - line) + 1U;
                    continue;
                }
            }
        }
        {
            UChar32 character;
            int32_t next = (int32_t)offset;
            U8_NEXT((const uint8_t *)line, next, (int32_t)length, character);
            if (character < 0) return false;
            const size_t width = (size_t)next - offset;
            if (width > output_capacity - *output_length) return false;
            memcpy(output + *output_length, line + offset, width);
            *output_length += width;
            offset = (size_t)next;
        }
    }
    return true;
}

static bool plain_subtitle(const char *raw, size_t raw_length, char **plain,
                           size_t *plain_length, vr_error *error) {
    size_t cursor = 0U;
    size_t filtered_length = 0U;
    size_t collapsed_length = 0U;
    char *filtered = NULL;
    bool pending_space = false;
    if (plain == NULL || plain_length == NULL || raw == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle input");
        return false;
    }
    *plain = NULL;
    *plain_length = 0U;
    if (!valid_utf8(raw, raw_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
        return false;
    }
    filtered = malloc(raw_length + 1U);
    if (filtered == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate subtitle review text");
        return false;
    }
    while (cursor + 3U <= raw_length &&
           (unsigned char)raw[cursor] == 0xefU &&
           (unsigned char)raw[cursor + 1U] == 0xbbU &&
           (unsigned char)raw[cursor + 2U] == 0xbfU) cursor += 3U;
    while (cursor < raw_length) {
        size_t end = cursor;
        size_t line_start;
        size_t line_length;
        size_t trimmed_start;
        size_t trimmed_length;
        while (end < raw_length && raw[end] != '\n') ++end;
        line_start = cursor;
        line_length = end - cursor;
        if (line_length != 0U && raw[line_start + line_length - 1U] == '\r') --line_length;
        if (!vr_management_trim_unicode_space(raw + line_start, line_length,
                                              &trimmed_start, &trimmed_length)) {
            free(filtered);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
            return false;
        }
        if (trimmed_length != 0U && !line_all_numeric(raw + line_start + trimmed_start,
                                                       trimmed_length) &&
            !contains_arrow(raw + line_start + trimmed_start, trimmed_length)) {
            if (!append_line_text(raw + line_start + trimmed_start, trimmed_length,
                                  filtered, raw_length, &filtered_length) ||
                filtered_length >= raw_length + 1U) {
                free(filtered);
                vr_error_set(error, VR_ERROR_INTERNAL, "subtitle normalization overflow");
                return false;
            }
            filtered[filtered_length++] = ' ';
        }
        if (end == raw_length) break;
        cursor = end + 1U;
    }
    cursor = 0U;
    while (cursor < filtered_length) {
        UChar32 character;
        int32_t next = (int32_t)cursor;
        U8_NEXT((const uint8_t *)filtered, next, (int32_t)filtered_length, character);
        if (character < 0) {
            free(filtered);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
            return false;
        }
        if (u_isUWhiteSpace(character)) {
            if (collapsed_length != 0U) pending_space = true;
        } else {
            const size_t width = (size_t)next - cursor;
            if (pending_space) filtered[collapsed_length++] = ' ';
            memmove(filtered + collapsed_length, filtered + cursor, width);
            collapsed_length += width;
            pending_space = false;
        }
        cursor = (size_t)next;
    }
    filtered[collapsed_length] = '\0';
    *plain = filtered;
    *plain_length = collapsed_length;
    return true;
}

static bool load_subtitle(vr_db_pool *database, const char *storage_root,
                          const char *task_id, char **plain, size_t *plain_length,
                          vr_error *error) {
    static const char query[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid "
        "AND kind='subtitle_srt'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *row = NULL;
    char *raw = NULL;
    size_t raw_length = 0U;
    bool succeeded = false;
    *plain = NULL;
    *plain_length = 0U;
    if (!vr_db_query_params(database, query, 1, (const char *const[]){task_id}, &row, error))
        return false;
    if (vr_db_result_rows(row) == 0U || vr_db_result_is_null(row, 0U, 0U)) {
        vr_db_result_free(row);
        *plain = calloc(1U, 1U);
        if (*plain == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate subtitle review text");
            return false;
        }
        return true;
    }
    {
        const char *key = vr_db_result_value(row, 0U, 0U, NULL);
        if (key == NULL || !vr_storage_read_file(storage_root, key,
                VR_REVIEW_SUBTITLE_MAX + 1U, &raw, &raw_length, error)) {
            vr_db_result_free(row);
            if (error != NULL && error->code == VR_ERROR_INVALID_ARGUMENT &&
                strstr(error->message, "read budget") != NULL)
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle too large for AI review");
            else if (error != NULL && error->code == VR_ERROR_NOT_FOUND)
                vr_error_set(error, VR_ERROR_INTERNAL, "subtitle storage file is unavailable");
            return false;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (raw_length > VR_REVIEW_SUBTITLE_MAX) {
        free(raw);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle too large for AI review");
        return false;
    }
    succeeded = plain_subtitle(raw, raw_length, plain, plain_length, error);
    free(raw);
    return succeeded;
}

static bool review_fingerprint(const char *meta_json, size_t meta_length,
                               const char *settings_json, size_t settings_length,
                               const char *subtitle, size_t subtitle_length,
                               char fingerprint[65], vr_error *error) {
    static const char empty_object[] = "{}";
    vr_json_document *meta = NULL;
    vr_json_document *settings = NULL;
    vr_json_document *object = NULL;
    vr_json_document *serialized_document = NULL;
    vr_json_value rules;
    char *compact = NULL;
    size_t compact_length = 0U;
    char *canonical = NULL;
    size_t canonical_length = 0U;
    unsigned char digest[32];
    static const char hex[] = "0123456789abcdef";
    size_t index;
    bool okay = false;
    memset(digest, 0, sizeof(digest));
    if (!vr_json_parse(meta_json, meta_length, VR_REVIEW_FINGERPRINT_JSON_MAX,
                       &meta, error) || !vr_json_root_is_object(meta) ||
        !vr_json_parse(settings_json, settings_length, 4U * 1024U * 1024U,
                       &settings, error) || !vr_json_root_is_object(settings) ||
        !vr_json_parse(empty_object, sizeof(empty_object) - 1U, 16U,
                       &object, error)) goto done;
    rules = vr_json_root_value(settings);
    if (!vr_json_object_set_i64(object, "revision", 3, error) ||
        !vr_json_object_copy_value(object, "meta", meta, vr_json_root_value(meta), error) ||
        !vr_json_object_copy_value(object, "rules", settings, rules, error) ||
        !vr_json_object_set_string(object, "subtitle", subtitle, subtitle_length, error) ||
        !vr_json_write(object, &compact, &compact_length, error) ||
        !vr_json_parse(compact, compact_length, VR_REVIEW_FINGERPRINT_JSON_MAX,
                       &serialized_document, error) ||
        !vr_json_write_canonical(serialized_document, VR_REVIEW_FINGERPRINT_JSON_MAX,
                                 &canonical, &canonical_length, error) ||
        !vr_crypto_sha256((const unsigned char *)canonical, canonical_length, digest)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "review fingerprint failed");
        goto done;
    }
    for (index = 0U; index < sizeof(digest); ++index) {
        fingerprint[index * 2U] = hex[digest[index] >> 4U];
        fingerprint[index * 2U + 1U] = hex[digest[index] & 0x0fU];
    }
    fingerprint[64] = '\0';
    okay = true;
done:
    vr_json_document_free(meta);
    vr_json_document_free(settings);
    vr_json_document_free(object);
    vr_json_document_free(serialized_document);
    free(compact);
    free(canonical);
    vr_crypto_clear(digest, sizeof(digest));
    return okay;
}

static bool default_review_json(bool enabled, char **response,
                                size_t *response_length, vr_error *error) {
    static const char empty_object[] = "{}";
    vr_json_document *document = NULL;
    bool okay;
    if (!vr_json_parse(empty_object, sizeof(empty_object) - 1U, 16U, &document, error))
        return false;
    okay = vr_json_object_set_bool(document, "enabled", enabled, error) &&
           vr_json_object_set_bool(document, "checked", false, error) &&
           vr_json_object_set_null(document, "ok", error) &&
           vr_json_object_set_null(document, "reason", error) &&
           vr_json_object_set_string_array(document, "matched_blocked_words", NULL, NULL, 0U, error) &&
           vr_json_object_set_null(document, "review_mode", error) &&
           vr_json_object_set_string_array(document, "risk_tags", NULL, NULL, 0U, error) &&
           vr_json_object_set_null(document, "title", error) &&
           vr_json_object_set_null(document, "summary", error) &&
           vr_json_object_set_i64(document, "subtitle_chars", 0, error) &&
           vr_json_object_set_null(document, "checked_at", error) &&
           vr_json_write(document, response, response_length, error);
    vr_json_document_free(document);
    return okay;
}

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

int vr_publish_review_read(vr_db_pool *database, const char *storage_root,
                           const char *task_id, char **response,
                           size_t *response_length, vr_error *error) {
    static const char task_sql[] = "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)";
    static const char saved_sql[] =
        "SELECT fingerprint,result::text FROM vr2_publish_reviews WHERE task_id=$1::uuid";
    vr_db_result *row = NULL;
    vr_json_document *settings = NULL;
    vr_json_document *saved_result = NULL;
    vr_json_payload meta = {0};
    char *settings_json = NULL;
    size_t settings_length = 0U;
    char *subtitle = NULL;
    size_t subtitle_length = 0U;
    char fingerprint[65];
    char *saved_fingerprint = NULL;
    char *result_json = NULL;
    bool enabled = true;
    bool have_saved = false;
    int result_code = 500;
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (database == NULL || storage_root == NULL || task_id == NULL ||
        response == NULL || response_length == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish review lookup");
        return 400;
    }
    vr_error_clear(error);
    if (!vr_db_query_params(database, task_sql, 1,
                            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U || vr_db_result_is_null(row, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task visibility query returned no row");
        goto done;
    }
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        vr_db_result_free(row);
        row = NULL;
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        result_code = 404;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_settings_review_json(database, &settings_json, &settings_length, error) ||
        !vr_json_parse(settings_json, settings_length, 4U * 1024U * 1024U,
                       &settings, error)) goto done;
    (void)vr_json_object_bool(settings, "enabled", &enabled);
    if (!vr_db_query_params(database, saved_sql, 1,
                            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 0U && !vr_db_result_is_null(row, 0U, 0U) &&
        !vr_db_result_is_null(row, 0U, 1U)) {
        size_t fingerprint_length = 0U;
        size_t result_length = 0U;
        const char *fingerprint_value = vr_db_result_value(row, 0U, 0U, &fingerprint_length);
        const char *result_value = vr_db_result_value(row, 0U, 1U, &result_length);
        if (fingerprint_value != NULL && result_value != NULL) {
            saved_fingerprint = malloc(fingerprint_length + 1U);
            result_json = malloc(result_length + 1U);
            if (saved_fingerprint == NULL || result_json == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate saved review");
                goto done;
            }
            memcpy(saved_fingerprint, fingerprint_value, fingerprint_length);
            saved_fingerprint[fingerprint_length] = '\0';
            memcpy(result_json, result_value, result_length);
            result_json[result_length] = '\0';
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (saved_fingerprint != NULL && result_json != NULL && strlen(saved_fingerprint) == 64U) {
        const vr_task_read_status meta_status = vr_task_publish_meta_json(
            database, storage_root, task_id, &meta, error);
        if (meta_status == VR_TASK_READ_ERROR) goto done;
        if (meta_status == VR_TASK_READ_OK) {
            if (!load_subtitle(database, storage_root, task_id,
                               &subtitle, &subtitle_length, error) ||
                !review_fingerprint(meta.data, meta.length, settings_json, settings_length,
                                    subtitle, subtitle_length, fingerprint, error)) goto done;
            if (strcmp(saved_fingerprint, fingerprint) == 0 &&
                vr_json_parse(result_json, strlen(result_json), 4U * 1024U * 1024U,
                              &saved_result, error) && vr_json_root_is_object(saved_result) &&
                vr_json_object_set_bool(saved_result, "enabled", enabled, error) &&
                vr_json_write(saved_result, response, response_length, error)) {
                have_saved = true;
            } else if (error->code != VR_ERROR_NONE) {
                goto done;
            }
        }
    }
    if (!have_saved && !default_review_json(enabled, response, response_length, error)) goto done;
    result_code = 200;
done:
    vr_db_result_free(row);
    vr_json_payload_clear(&meta);
    vr_json_document_free(settings);
    vr_json_document_free(saved_result);
    free(settings_json);
    free(saved_fingerprint);
    free(result_json);
    free(subtitle);
    if (result_code != 200) {
        free(*response);
        *response = NULL;
        *response_length = 0U;
        if (result_code == 500) result_code = error_status(error);
    }
    return result_code;
}
