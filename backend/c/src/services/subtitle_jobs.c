#include "videoroll/subtitle_jobs.h"

#include "subtitle_request.h"
#include "subtitle_standalone_admission.h"
#include "videoroll/storage.h"
#include "videoroll/dubbing_status.h"
#include "videoroll/task_publish_reconcile.h"
#include "videoroll/agent_verification.h"

#include <inttypes.h>
#include <errno.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utf16.h>
#include <unicode/utf8.h>

typedef struct {
    const char *updated_at;
    const char *old_job_id;
    const char *old_request_json;
    const char *raw_key;
} vr_subtitle_bulk_resume_guard;

static bool native_mixed_publish_enabled(void) {
    const char *outbox = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    const char *mixed = getenv("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH");
    const char *sau = getenv("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH");
    return outbox != NULL && strcmp(outbox, "true") == 0 &&
           mixed != NULL && strcmp(mixed, "true") == 0 &&
           sau != NULL && strcmp(sau, "true") == 0;
}

static bool reply(const vr_db_result *row, size_t column, char **json, vr_error *error) {
    size_t length;
    const char *value = vr_db_result_value(row, 0U, column, &length);
    if (value == NULL || (*json = malloc(length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "subtitle result is unavailable");
        return false;
    }
    memcpy(*json, value, length + 1U);
    return true;
}

static bool verify_original(vr_db_transaction *tx, const char *root,
                            const vr_subtitle_request *request, vr_error *error) {
    static const char asset_sql[] =
        "SELECT a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id"
        " WHERE a.task_id=$1::uuid AND a.kind='video_raw' AND a.storage_key=$2"
        " AND t.runtime_owner='rust' ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a";
    static const char ledger_sql[] =
        "SELECT state='live' AND checksum_sha256=$2 AND size_bytes=$3::bigint"
        " FROM storage_objects WHERE storage_key=$1 FOR UPDATE";
    vr_db_result *row = NULL;
    uint64_t size;
    char sha[65], bytes[32];
    bool okay = false;
    if (strncmp(request->raw_key, "v2/", 3U) == 0) return true;
    if (!vr_db_transaction_query(tx, asset_sql, 2,
            (const char *const[]){request->task_id, request->raw_key}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "original asset does not belong to Rust task");
        goto done;
    }
    if (!vr_storage_file_sha256(root, request->raw_key, sha, &size, error)) {
        if (error->code == VR_ERROR_NOT_FOUND)
            vr_error_set(error, VR_ERROR_INTERNAL, "original asset file is unavailable");
        else if (strcmp(error->message, "storage file is not regular") == 0)
            vr_error_set(error, VR_ERROR_CONFLICT, "original asset is not a regular file");
        goto done;
    }
    (void)snprintf(bytes, sizeof(bytes), "%" PRIu64, size);
    const char *saved_sha = vr_db_result_value(row, 0U, 0U, NULL);
    const char *saved_size = vr_db_result_value(row, 0U, 1U, NULL);
    if (size == 0U || (saved_sha != NULL && *saved_sha != '\0' && strcasecmp(saved_sha, sha) != 0) ||
        (saved_size != NULL && strcmp(saved_size, bytes) != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "original asset checksum or size mismatch");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(tx, ledger_sql, 3,
            (const char *const[]){request->raw_key, sha, bytes}, &row, error)) goto done;
    const char *matches = vr_db_result_value(row, 0U, 0U, NULL);
    okay = vr_db_result_rows(row) == 0U || (matches != NULL && strcmp(matches, "t") == 0);
    if (!okay) vr_error_set(error, VR_ERROR_CONFLICT, "original asset registry identity mismatch");
done:
    vr_db_result_free(row);
    return okay;
}

static int error_status(const vr_error *error) {
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

static bool bulk_resume_guard_check(vr_db_transaction *tx, const char *task_id,
                                    const vr_subtitle_bulk_resume_guard *guard,
                                    vr_error *error) {
    static const char lock_sql[] =
        "LOCK TABLE pipeline_runs,operation_inbox,assets,subtitles,subtitle_jobs,"
        "render_jobs,render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events "
        "IN SHARE ROW EXCLUSIVE MODE NOWAIT";
    static const char snapshot_sql[] =
        "SELECT t.runtime_owner='rust' AND t.status='failed'::task_status"
        " AND t.updated_at=$2::timestamptz AND t.source_license::text<>'unknown'"
        " AND t.stopped_status IS NULL AND t.active_publish_batch_id IS NULL"
        " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=t.id)"
        " AND (SELECT id FROM subtitle_jobs WHERE task_id=t.id"
        "      ORDER BY created_at DESC,id DESC LIMIT 1) IS NOT DISTINCT FROM $3::uuid"
        " AND (SELECT request_json FROM subtitle_jobs WHERE task_id=t.id"
        "      ORDER BY created_at DESC,id DESC LIMIT 1) IS NOT DISTINCT FROM $4::jsonb"
        " AND (SELECT storage_key FROM assets WHERE task_id=t.id"
        "      AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1)"
        "      IS NOT DISTINCT FROM $5::text"
        " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=t.id)"
        " AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=t.id)"
        " AND NOT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=t.id AND engine='rust-v2')"
        " FROM tasks t WHERE t.id=$1::uuid";
    static const char cleanup_blocked_sql[] =
        "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
        "   AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))"
        " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid"
        "   AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
        " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
        "   (state::text IN ('draft','submitting','unknown') OR"
        "    (state::text='submitted' AND response_json->>'runtime'='rust'"
        "     AND response_json->>'receipt_verified'='false'"
        "     AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
        " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
        " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
        " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2'"
        "   AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
        " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid AND"
        "   (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
        "    OR (status IN ('paused','preview_ready','needs_review') AND updated_at>now()-interval '7 days')))"
        " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid"
        "   AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
        "   AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
        "   AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p"
        "     WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
        " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
        "   AND state NOT IN ('submitted','published','failed'))";
    vr_db_result *result = NULL;
    bool valid_snapshot = false;
    bool blocked = false;
    char blockers[2048];
    if (guard == NULL || guard->updated_at == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid recent subtitle resume guard");
        return false;
    }
    if (!vr_db_transaction_query(tx, lock_sql, 0, NULL, &result, error)) {
        if (error->code == VR_ERROR_LOCK_BUSY)
            vr_error_set(error, VR_ERROR_CONFLICT, "another worker is changing a recovery ledger");
        return false;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(tx, snapshot_sql, 5,
            (const char *const[]){task_id, guard->updated_at, guard->old_job_id,
                                  guard->old_request_json, guard->raw_key},
            &result, error)) return false;
    const char *valid = vr_db_result_value(result, 0U, 0U, NULL);
    valid_snapshot = valid != NULL && strcmp(valid, "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (!valid_snapshot) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "task or recovery ledger changed or is unsettled");
        return false;
    }
    if (!vr_task_ownership_blockers(tx, task_id, blockers,
                                    sizeof(blockers), error)) return false;
    if (blockers[0] != '\0') {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "task or recovery ledger changed or is unsettled");
        return false;
    }
    if (!vr_db_transaction_query(tx, cleanup_blocked_sql, 1,
            (const char *const[]){task_id}, &result, error)) return false;
    const char *busy = vr_db_result_value(result, 0U, 0U, NULL);
    blocked = busy != NULL && strcmp(busy, "t") == 0;
    vr_db_result_free(result);
    if (blocked) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "task or recovery ledger changed or is unsettled");
        return false;
    }
    return true;
}

static bool selective_indices_are_integers(const vr_json_document *document,
                                           vr_json_value values, vr_error *error) {
    if (!vr_json_value_is_array(document, values)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "selective indices must be integers");
        return false;
    }
    size_t count = vr_json_value_size(document, values);
    for (size_t i = 0U; i < count; ++i) {
        int64_t index;
        if (!vr_json_value_i64(document, vr_json_array_get_value(document, values, i), &index)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "selective indices must be integers");
            return false;
        }
    }
    return true;
}

static vr_json_value action_value(const vr_json_document *document, vr_json_value root,
                                  const char *key) {
    vr_json_value value = vr_json_object_get_value(document, root, key);
    return vr_json_value_is_null(document, value) ? NULL : value;
}

static bool action_string(const vr_json_document *document, vr_json_value root,
                          const char *key, const char **text, size_t *length,
                          vr_error *error) {
    vr_json_value value = action_value(document, root, key);
    if (value == NULL) return true;
    if (!vr_json_value_is_string(document, value, text, length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid subtitle job field types or limits");
        return false;
    }
    return true;
}

static bool action_bool(const vr_json_document *document, vr_json_value root,
                        const char *key, bool *present, bool *result,
                        vr_error *error) {
    vr_json_value value = action_value(document, root, key);
    *present = value != NULL;
    if (value == NULL) return true;
    if (!vr_json_value_is_bool(document, value, result)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid subtitle job field types or limits");
        return false;
    }
    return true;
}

static bool action_integer(const vr_json_document *document, vr_json_value root,
                           const char *key, int64_t minimum, int64_t maximum,
                           bool *present, int64_t *result, vr_error *error) {
    vr_json_value value = action_value(document, root, key);
    *present = value != NULL;
    if (value == NULL) return true;
    if (!vr_json_value_i64(document, value, result) ||
        *result < minimum || *result > maximum) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid subtitle job field types or limits");
        return false;
    }
    return true;
}

static bool string_is(const char *text, size_t length, const char *expected) {
    return text != NULL && strlen(expected) == length && memcmp(text, expected, length) == 0;
}

static bool unicode_text_info(const char *text, size_t length, size_t *characters,
                              bool *nonblank) {
    int32_t offset = 0;
    size_t count = 0U;
    bool has_nonblank = false;
    if (length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        if (!u_isUWhiteSpace(codepoint)) has_nonblank = true;
        ++count;
    }
    *characters = count;
    *nonblank = has_nonblank;
    return true;
}

static char *normalize_glossary_term(const char *text, size_t length) {
    UErrorCode status = U_ZERO_ERROR;
    const UNormalizer2 *nfkc = unorm2_getNFKCInstance(&status);
    UChar *source = NULL, *normalized = NULL, *lower = NULL, *filtered = NULL;
    char *result = NULL;
    int32_t source_length = 0, normalized_length, lower_length, output_length = 0;
    int32_t utf8_length = 0;
    bool pending_space = false;
    if (U_FAILURE(status) || length > (size_t)INT32_MAX) return NULL;
    status = U_ZERO_ERROR;
    (void)u_strFromUTF8(NULL, 0, &source_length, text, (int32_t)length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    source = calloc((size_t)source_length + 1U, sizeof(*source));
    if (source == NULL) goto done;
    (void)u_strFromUTF8(source, source_length + 1, NULL, text, (int32_t)length, &status);
    if (U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    normalized_length = unorm2_normalize(nfkc, source, source_length, NULL, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    normalized = calloc((size_t)normalized_length + 1U, sizeof(*normalized));
    if (normalized == NULL) goto done;
    normalized_length = unorm2_normalize(nfkc, source, source_length, normalized,
                                          normalized_length + 1, &status);
    if (U_FAILURE(status)) goto done;
    /* Rust norm uses flat_map(char::to_lowercase), not context-sensitive
     * whole-string lowercasing. Size and apply full ICU mapping per scalar
     * (including expansions such as U+0130). Input is already bounded to
     * 240 source scalars by validate_action_glossary. */
    lower_length = 0;
    for (int32_t i = 0; i < normalized_length;) {
        int32_t width = U16_IS_LEAD(normalized[i]) && i + 1 < normalized_length &&
                        U16_IS_TRAIL(normalized[i + 1]) ? 2 : 1;
        status = U_ZERO_ERROR;
        int32_t needed = u_strToLower(NULL, 0, normalized + i, width, "root", &status);
        if ((status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) ||
            needed < 0 || needed > INT32_MAX - lower_length - 1) goto done;
        lower_length += needed;
        i += width;
    }
    lower = calloc((size_t)lower_length + 1U, sizeof(*lower));
    filtered = calloc((size_t)lower_length + 1U, sizeof(*filtered));
    if (lower == NULL || filtered == NULL) goto done;
    int32_t lower_written = 0;
    for (int32_t i = 0; i < normalized_length;) {
        int32_t width = U16_IS_LEAD(normalized[i]) && i + 1 < normalized_length &&
                        U16_IS_TRAIL(normalized[i + 1]) ? 2 : 1;
        status = U_ZERO_ERROR;
        int32_t written = u_strToLower(lower + lower_written, lower_length - lower_written + 1,
                                       normalized + i, width, "root", &status);
        if (U_FAILURE(status) || written < 0 || written > lower_length - lower_written) goto done;
        lower_written += written;
        i += width;
    }
    if (lower_written != lower_length) goto done;
    for (int32_t offset = 0; offset < lower_length;) {
        UChar32 codepoint;
        uint32_t first = (uint32_t)lower[offset++];
        if (first >= UINT32_C(0xd800) && first <= UINT32_C(0xdbff) && offset < lower_length) {
            uint32_t second = (uint32_t)lower[offset];
            if (second >= UINT32_C(0xdc00) && second <= UINT32_C(0xdfff)) {
                ++offset;
                codepoint = (UChar32)(UINT32_C(0x10000) +
                    ((first - UINT32_C(0xd800)) << 10U) + second - UINT32_C(0xdc00));
            } else {
                codepoint = (UChar32)first;
            }
        } else {
            codepoint = (UChar32)first;
        }
        if (u_isUWhiteSpace(codepoint) || codepoint == '_' || codepoint == '-') {
            if (output_length > 0) pending_space = true;
            continue;
        }
        if (pending_space) filtered[output_length++] = (UChar)0x20;
        pending_space = false;
        U16_APPEND_UNSAFE(filtered, output_length, codepoint);
    }
    status = U_ZERO_ERROR;
    (void)u_strToUTF8(NULL, 0, &utf8_length, filtered, output_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    result = malloc((size_t)utf8_length + 1U);
    if (result == NULL) goto done;
    (void)u_strToUTF8(result, utf8_length + 1, NULL, filtered, output_length, &status);
    if (U_FAILURE(status)) {
        free(result);
        result = NULL;
    }
done:
    free(source);
    free(normalized);
    free(lower);
    free(filtered);
    return result;
}

static bool validate_action_glossary(const vr_json_document *document, vr_json_value root,
                                     vr_error *error) {
    vr_json_value glossary = action_value(document, root, "translate_glossary");
    char *normalized[64] = {0};
    size_t count = 0U;
    bool okay = false;
    if (glossary == NULL) return true;
    if (!vr_json_value_is_object(document, glossary)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "translate_glossary must be an object");
        return false;
    }
    count = vr_json_value_size(document, glossary);
    if (count > 64U) goto invalid;
    for (size_t i = 0U; i < count; ++i) {
        const char *key;
        size_t key_length, key_chars, value_length, value_chars;
        vr_json_value value;
        const char *translation;
        bool key_nonblank, value_nonblank;
        if (!vr_json_object_entry_at(document, glossary, i, &key, &key_length, &value) ||
            !vr_json_value_is_string(document, value, &translation, &value_length) ||
            !unicode_text_info(key, key_length, &key_chars, &key_nonblank) ||
            !unicode_text_info(translation, value_length, &value_chars, &value_nonblank) ||
            !key_nonblank || !value_nonblank || key_chars > 240U || value_chars > 240U)
            goto invalid;
        normalized[i] = normalize_glossary_term(key, key_length);
        if (normalized[i] == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize translation glossary");
            goto done;
        }
        if (normalized[i][0] == '\0') goto invalid;
        for (size_t j = 0U; j < i; ++j) {
            if (strcmp(normalized[i], normalized[j]) == 0) goto invalid;
        }
    }
    okay = true;
    goto done;
invalid:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                 "invalid translation glossary (maximum 64 distinct bounded term mappings)");
done:
    for (size_t i = 0U; i < count && i < 64U; ++i) free(normalized[i]);
    return okay;
}

static bool validate_manual_action_shape(const vr_json_document *document, vr_error *error) {
    vr_json_value root = vr_json_root_value(document);
    const char *text = NULL;
    size_t length = 0U;
    bool present, value;
    int64_t number;
    if (!vr_json_value_is_object(document, root)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle action must be an object");
        return false;
    }
    vr_json_value resume_node = vr_json_object_get_value(document, root, "resume");
    if (resume_node != NULL && !vr_json_value_is_bool(document, resume_node, &value)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job field types or limits");
        return false;
    }
    static const char *const string_fields[] = {
        "ass_style", "video_codec", "video_preset", "asr_engine", "asr_language",
        "asr_model", "translate_provider", "translate_model_provider_id",
        "translate_model_id", "target_lang", "translate_style", "youtube_subtitle_mode"
    };
    for (size_t i = 0U; i < sizeof(string_fields) / sizeof(string_fields[0]); ++i) {
        if (!action_string(document, root, string_fields[i], &text, &length, error)) return false;
    }
    static const char *const bool_fields[] = {
        "burn_in", "soft_sub", "use_intel_gpu", "translate_enabled", "bilingual",
        "prefer_youtube_subtitles", "translate_enable_summary", "auto_publish"
    };
    for (size_t i = 0U; i < sizeof(bool_fields) / sizeof(bool_fields[0]); ++i) {
        if (!action_bool(document, root, bool_fields[i], &present, &value, error)) return false;
    }
    /* These are serde field widths, not the later business ranges. */
    if (!action_integer(document, root, "video_crf", 0, UINT8_MAX, &present, &number, error) ||
        !action_integer(document, root, "primary_font_scale_percent", 0, UINT32_MAX, &present, &number, error) ||
        !action_integer(document, root, "secondary_font_scale_percent", 0, UINT32_MAX, &present, &number, error) ||
        !action_integer(document, root, "translate_batch_size", INT32_MIN, INT32_MAX, &present, &number, error) ||
        !action_integer(document, root, "translate_parallelism", INT32_MIN, INT32_MAX, &present, &number, error))
        return false;
    vr_json_value formats = action_value(document, root, "formats");
    if (formats != NULL) {
        if (!vr_json_value_is_array(document, formats)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job field types or limits");
            return false;
        }
        for (size_t i = 0U; i < vr_json_value_size(document, formats); ++i) {
            if (!vr_json_value_is_string(document, vr_json_array_get_value(document, formats, i),
                                         &text, &length)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job field types or limits");
                return false;
            }
        }
    }
    return true;
}

static bool validate_manual_action(const vr_json_document *document, vr_error *error,
                                   char mode[16], bool *has_mode) {
    static const char *const engines[] = {
        "auto", "openvino", "cuda-whisper", "auto-local", "cloudflare-workers-ai"
    };
    vr_json_value root = vr_json_root_value(document);
    const char *text = NULL;
    size_t length = 0U;
    bool present, value;
    int64_t number;
    /* Follow subtitle_config's semantic order after read_task. */
    if (!validate_action_glossary(document, root, error)) return false;
    if (!action_integer(document, root, "translate_batch_size", 1, 50, &present, &number, error)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "translation batch size must be 1..50");
        return false;
    }
    if (!action_integer(document, root, "translate_parallelism", 1, 8, &present, &number, error)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "translation parallelism must be 1..8");
        return false;
    }
    vr_json_value engine = action_value(document, root, "asr_engine");
    bool allowed_engine = engine == NULL;
    if (engine != NULL) {
        if (!vr_json_value_is_string(document, engine, &text, &length)) return false;
        for (size_t i = 0U; i < sizeof(engines) / sizeof(engines[0]); ++i)
            allowed_engine = allowed_engine || string_is(text, length, engines[i]);
    }
    bool model_not_allowed = action_value(document, root, "asr_model") != NULL &&
        (engine == NULL || string_is(text, length, "auto"));
    if (!action_bool(document, root, "auto_publish", &present, &value, error)) return false;
    if (!allowed_engine || model_not_allowed || (present && value) ||
        action_value(document, root, "publish_payload") != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "selected legacy subtitle source, engine, summary or automatic publish option has no native V2 equivalent");
        return false;
    }
    vr_json_value formats = action_value(document, root, "formats");
    if (formats != NULL) {
        for (size_t i = 0U; i < vr_json_value_size(document, formats); ++i) {
            if (!vr_json_value_is_string(document, vr_json_array_get_value(document, formats, i),
                                         &text, &length) ||
                (!string_is(text, length, "srt") && !string_is(text, length, "ass"))) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "only srt and ass subtitle formats supported by V2");
                return false;
            }
        }
    }
    if (!action_integer(document, root, "primary_font_scale_percent", 25, 300, &present, &number, error) ||
        !action_integer(document, root, "secondary_font_scale_percent", 25, 300, &present, &number, error)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle font scales must be 25..300");
        return false;
    }
    bool prefer_present = action_value(document, root, "prefer_youtube_subtitles") != NULL;
    bool mode_present = action_value(document, root, "youtube_subtitle_mode") != NULL;
    *has_mode = prefer_present || mode_present;
    if (*has_mode) {
        bool prefer = true;
        if (prefer_present && !vr_json_value_is_bool(document,
                action_value(document, root, "prefer_youtube_subtitles"), &prefer)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "prefer_youtube_subtitles must be boolean");
            return false;
        }
        const char *raw = "";
        size_t raw_length = 0U;
        if (mode_present && !vr_json_value_is_string(document,
                action_value(document, root, "youtube_subtitle_mode"), &raw, &raw_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "youtube_subtitle_mode must be a string");
            return false;
        }
        size_t start = 0U, end = 0U;
        int32_t offset = 0;
        size_t last_nonspace = 0U;
        bool started = false;
        while (offset < (int32_t)raw_length) {
            int32_t beginning = offset;
            UChar32 codepoint;
            U8_NEXT((const uint8_t *)raw, offset, (int32_t)raw_length, codepoint);
            if (codepoint < 0 || codepoint == 0) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "youtube_subtitle_mode must be off, target or auto_source");
                return false;
            }
            if (!u_isUWhiteSpace(codepoint)) {
                if (!started) {
                    start = (size_t)beginning;
                    started = true;
                }
                last_nonspace = (size_t)offset;
            }
        }
        end = last_nonspace;
        if (!started || end <= start) {
            (void)snprintf(mode, 16U, "%s", prefer ? "target" : "off");
        } else {
            size_t trimmed = end - start;
            if (trimmed >= 16U) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "youtube_subtitle_mode must be off, target or auto_source");
                return false;
            }
            for (size_t i = 0U; i < trimmed; ++i) {
                char c = raw[start + i];
                mode[i] = c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
            }
            mode[trimmed] = '\0';
            if (strcmp(mode, "off") != 0 && strcmp(mode, "target") != 0 &&
                strcmp(mode, "auto_source") != 0) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "youtube_subtitle_mode must be off, target or auto_source");
                return false;
            }
        }
    } else {
        mode[0] = '\0';
    }
    vr_json_value codec = action_value(document, root, "video_codec");
    if (codec != NULL && (!vr_json_value_is_string(document, codec, &text, &length) ||
        (!string_is(text, length, "h264") && !string_is(text, length, "av1")))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "V2 supports only h264 or av1 render codec");
        return false;
    }
    return true;
}

static bool check_subtitle_overrides_limit(const char *overrides, vr_error *error) {
    if (!overrides) {
        vr_error_set(error, VR_ERROR_INTERNAL, "missing subtitle override configuration");
        return false;
    }
    size_t config_length = strlen(overrides);
    if (config_length <= VR_SUBTITLE_OVERRIDES_LIMIT) return true;
    vr_json_document *document = NULL;
    char *compact = NULL;
    size_t compact_length = 0U;
    bool serialized = vr_json_parse(overrides, config_length, 4U * 1024U * 1024U, &document, error) &&
                      vr_json_write(document, &compact, &compact_length, error);
    vr_json_document_free(document);
    free(compact);
    if (!serialized) return false;
    if (compact_length > VR_SUBTITLE_OVERRIDES_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "workflow overrides exceed 64KB");
        return false;
    }
    return true;
}

static int subtitle_job_create(vr_db_pool *database, const char *root, const char *body,
                               size_t length, int action_mode, const char *action_overrides,
                               const vr_subtitle_bulk_resume_guard *bulk_guard,
                               char **response, vr_error *error) {
    static const char task_sql[] =
        "SELECT lower(t.status::text),t.runtime_owner,"
        " COALESCE(lower(trim(origin_kind)) IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false)"
        " OR COALESCE(lower(trim(split_part(created_by,';',1)))"
        " IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false)"
        " FROM tasks t WHERE t.id=$1::uuid FOR UPDATE OF t";
    /* Selective retranslation's original V1Task visibility and eager
     * Chrono timestamp decode precede terminal and snapshot checks.
     * Keep shared request/action modes unchanged. This path does not
     * serialize the task timestamps, so all Chrono-valid finite years
     * representable by PostgreSQL are acceptable. */
    static const char retranslate_task_sql[] =
        "SELECT lower(t.status::text),t.runtime_owner,"
        " COALESCE(lower(trim(origin_kind)) IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false)"
        " OR COALESCE(lower(trim(split_part(created_by,';',1)))"
        " IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false),"
        " CASE WHEN t.created_at IS NULL OR t.updated_at IS NULL"
        " OR NOT isfinite(t.created_at) OR NOT isfinite(t.updated_at) THEN 'invalid'"
        " WHEN extract(year FROM t.created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM t.updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM tasks t WHERE t.id=$1::uuid"
        " AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v WHERE v.task_id=t.id))"
        " FOR UPDATE OF t";
    static const char legacy_sql[] =
        "SELECT jsonb_build_object('job_id',id,'status',status::text)::text"
        " FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running')"
        " ORDER BY created_at,id LIMIT 1";
    static const char raw_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='video_raw'"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char has_raw_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)";
    static const char guard_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt')"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.stage='subtitle' AND j.state IN ('pending','running','awaiting')"
        " AND w.state='running' AND w.current_stage='subtitle'),"
        " EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND ("
        " (stage='publish' AND (state IN ('pending','running','awaiting','unknown')"
        " OR (state='succeeded' AND COALESCE(result->>'skipped','')='')))"
        " OR (stage='sau_publish' AND state IN ('queued','dispatching','accepted','submitted','published','unknown'))))"
        " OR (EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid AND runtime_engine='rust-task-cutover'"
        " AND status='completed') AND EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid))"
        " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
        " (state::text IN ('draft','submitting','submitted','published','unknown')"
        " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
        " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))";
    static const char configuration_sql[] =
        "SELECT (jsonb_build_object('standalone_subtitle_runtime_profile',$1::boolean,"
        " 'subtitle',CASE WHEN NOT $1::boolean THEN $3::jsonb WHEN $2::boolean THEN '{\"resume\":true}'::jsonb"
        " ELSE '{}'::jsonb END,'render',CASE WHEN $1::boolean THEN '{}'::jsonb ELSE $4::jsonb END)"
        " || CASE WHEN NOT $1::boolean THEN"
        " '{\"auto_publish\":false,\"auto_publish_platforms\":[],\"auto_dub_p2\":false}'::jsonb ELSE '{}'::jsonb END"
        " || CASE WHEN $5::jsonb IS NOT NULL THEN jsonb_build_object('subtitle_resume_plan',$5::jsonb)"
        " ELSE '{}'::jsonb END||COALESCE($6::jsonb,'{}'::jsonb)"
        " || CASE WHEN $7::boolean THEN"
        " '{\"auto_publish\":false,\"auto_publish_platforms\":[],\"auto_dub_p2\":false,"
        "\"historical_adoption\":true}'::jsonb ELSE '{}'::jsonb END)::text";
    static const char explicit_after_render_sql[] =
        "SELECT jsonb_build_object('after_render_publish',$1::jsonb,"
        " 'after_render_input',jsonb_build_object('key',$2::text,'sha256',$3::text),"
        " 'auto_publish',true,'auto_publish_platforms',($1::jsonb)->'platforms',"
        " 'auto_dub_p2',false)::text";
    static const char resume_action_sql[] =
        "SELECT (jsonb_build_object('auto_publish',false,'auto_publish_platforms','[]'::jsonb)||"
        " CASE WHEN $1::jsonb IS NOT NULL THEN jsonb_build_object('subtitle_resume_plan',$1::jsonb,"
        " 'auto_dub_p2',false,'standalone_subtitle_runtime_profile',false)"
        " ELSE '{}'::jsonb END)::text";
    static const char plan_owner_sql[] =
        "SELECT ($1::jsonb->>'original_job')=$2::text";
    static const char latest_sql[] =
        "SELECT w.id::text,w.state,w.current_stage,NOT EXISTS(SELECT 1 FROM jsonb_each($2::jsonb) AS c(k,v)"
        " WHERE CASE WHEN c.k IN ('subtitle','render') THEN EXISTS(SELECT 1 FROM jsonb_each(c.v) AS p(k,v)"
        " WHERE (w.configuration->c.k->p.k) IS DISTINCT FROM p.v)"
        " ELSE (w.configuration->c.k) IS DISTINCT FROM c.v END)"
        " FROM vr2_workflows w WHERE w.task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE OF w";
    static const char existing_job_sql[] =
        "SELECT state,jsonb_build_object('job_id',id,'status',CASE WHEN $2::integer IN (2,3) THEN state"
        " WHEN state IN ('pending','awaiting') THEN 'queued' ELSE state END)::text"
        " FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='subtitle'"
        " ORDER BY created_at DESC LIMIT 1";
    static const char action_workflow_sql[] =
        "SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL"
        " OR NOT isfinite(created_at) OR NOT isfinite(updated_at) THEN 'invalid'"
        " WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM vr2_workflows WHERE id=$1::uuid";
    static const char insert_sql[] =
        "WITH previous AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM previous),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM previous),'{}'::jsonb) AS config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','subtitle',"
        " CASE WHEN $3::integer=2 AND jsonb_typeof(config)<>'object' THEN config ELSE"
        " ((config-(CASE WHEN $3::integer=1 THEN ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','legacy_auto_runtime_profile','selective_retranslate',"
        " 'subtitle_resume_plan','auto_publish','auto_publish_platforms','auto_dub_p2','dubbing','publish',"
        " 'auto_publish_dubbing_job_id','p1_first','parallel_echo','parallel_youdub','post_publish_p2',"
        " 'post_publish_auto_append']::text[] WHEN $3::integer IN (2,3) THEN ARRAY['source_recovery','manual_download_only',"
        " 'manual_download_enqueued','after_render_publish','after_render_input','subtitle_resume_plan',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[]"
        " ELSE ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','legacy_auto_runtime_profile','subtitle','render',"
        " 'selective_retranslate','subtitle_resume_plan','auto_publish','auto_publish_platforms','auto_dub_p2',"
        " 'dubbing','publish','auto_publish_dubbing_job_id','p1_first','parallel_echo','parallel_youdub',"
        " 'post_publish_p2','post_publish_auto_append']::text[] END))||CASE WHEN $3::integer IN (1,2,3) THEN"
        " (($2::jsonb-ARRAY['subtitle','render']::text[])||jsonb_build_object('subtitle',"
        " (CASE WHEN jsonb_typeof(config->'subtitle')='object' THEN config->'subtitle' ELSE '{}'::jsonb END)||"
        " COALESCE(($2::jsonb)->'subtitle','{}'::jsonb))||"
        " CASE WHEN ($2::jsonb) ? 'render' THEN jsonb_build_object('render',"
        " (CASE WHEN jsonb_typeof(config->'render')='object' THEN config->'render' ELSE '{}'::jsonb END)||"
        " COALESCE(($2::jsonb)->'render','{}'::jsonb))"
        " ELSE '{}'::jsonb END)"
        " ELSE $2::jsonb END) END FROM base RETURNING id,generation),"
        " ordinary_job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine) SELECT gen_random_uuid(),id,$1::uuid,'subtitle',"
        " generation,'vr2:'||id::text||':subtitle:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow WHERE NOT $4::boolean RETURNING id),"
        " selective_job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine) SELECT gen_random_uuid(),id,$1::uuid,'subtitle',"
        " generation,'vr2:'||id::text||':subtitle:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow WHERE $4::boolean ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " job AS (SELECT id FROM ordinary_job UNION ALL SELECT id FROM selective_job),"
        " task AS (UPDATE tasks SET status='downloaded',error_code=NULL,error_message=NULL,updated_at=now()"
        " WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        " jsonb_build_object('generation',generation,'stage','subtitle') FROM workflow)"
        " SELECT jsonb_build_object('job_id',job.id,'status',CASE WHEN $3::integer IN (2,3)"
        " THEN 'pending' ELSE 'queued' END)::text,workflow.id::text"
        " FROM workflow LEFT JOIN job ON true WHERE $4::boolean OR job.id IS NOT NULL";

    vr_subtitle_request request = {0};
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL, *config = NULL;
    char *plan = NULL, *selective_overrides = NULL, *after_render_overrides = NULL;
    char flow_id[37];
    char raw_sha[65];
    int code = 500;
    *response = NULL;
    if (action_mode==0 ? !vr_subtitle_read_standalone_request(body,length,&request,error) :
        !vr_subtitle_read_request(body,length,&request,error)) goto done;
    const char *const task[] = {request.task_id};
    if (!vr_db_transaction_begin(database, &tx, error) ||
        !vr_db_transaction_query(tx, (action_mode==0||action_mode==1)?retranslate_task_sql:task_sql, 1, task, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, action_mode == 2
                     ? "V2-owned task not found" : "V2 task not found");
        goto done;
    }
    if (action_mode==0||action_mode==1) {
        const char *time_guard=vr_db_result_value(row,0U,3U,NULL);
        if (!time_guard || strcmp(time_guard,"ok")) {
            vr_error_set(error,VR_ERROR_INTERNAL,action_mode==1?"retranslation task timestamps cannot decode as Chrono UTC":"subtitle task timestamps cannot decode as Chrono UTC");goto done;
        }
    }
    const char *status = vr_db_result_value(row, 0U, 0U, NULL);
    const char *owner = vr_db_result_value(row, 0U, 1U, NULL);
    bool rust_owned = owner != NULL && strcmp(owner, "rust") == 0;
    if (action_mode == 2 && !rust_owned) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2-owned task not found");
        goto done;
    }
    if (strcmp(status, "published") == 0 || strcmp(status, "canceled") == 0 || strcmp(status, "publishing") == 0) {
        if (action_mode == 2) {
            const char *upper = strcmp(status, "published") == 0 ? "PUBLISHED" :
                                strcmp(status, "canceled") == 0 ? "CANCELED" : "PUBLISHING";
            vr_error_set(error, VR_ERROR_CONFLICT, "task status %s forbids stage restart", upper);
        } else {
            vr_error_set(error, VR_ERROR_CONFLICT,action_mode==1?"stopped or published task cannot retranslate":"task is stopped or already publishing/published");
        }
        goto done;
    }
    if (!request.explicit_profile)
        request.automatic = strcmp(vr_db_result_value(row, 0U, 2U, NULL), "t") == 0;
    vr_db_result_free(row);
    row = NULL;
    if (action_mode == 4 &&
        !bulk_resume_guard_check(tx, request.task_id, bulk_guard, error)) goto done;
    if (!vr_db_transaction_query(tx, legacy_sql, 1, task, &row, error)) goto done;
    if (vr_db_result_rows(row) == 1U && action_mode == 0) {
        if (reply(row, 0U, response, error)) code = 200;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (action_mode == 0 || action_mode == 3 || action_mode == 4) {
        if (!vr_db_transaction_query(tx, raw_sql, 1, task, &row, error)) goto done;
        const char *latest = vr_db_result_value(row, 0U, 0U, NULL);
        if (latest == NULL || strcmp(latest, request.raw_key) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         action_mode == 3 ? "stage subtitle requires an existing V2 video_raw asset" :
                         "requested input.key is not the task's current raw video asset");
            goto done;
        }
        vr_db_result_free(row);
        row = NULL;
        if (action_mode == 0 && !verify_original(tx, root, &request, error)) goto done;
        if (action_mode == 4) {
            char digest[65];
            if (!vr_subtitle_asset_digest(tx, root, request.task_id, "video_raw",
                                          request.raw_key, digest, error)) goto done;
        }
    }
    if (action_mode == 4 && request.selective) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "selective historical retranslation needs explicit resume");
        goto done;
    }
    if (request.selective &&
        !selective_indices_are_integers(request.document, request.selective_indices, error)) goto done;
    if(action_mode==0&&request.standalone_invalid_base) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"base snapshot key must be string");goto done;
    }
    if (request.selective &&
        !vr_subtitle_retranslate_prepare(tx, root, &request, &selective_overrides, error)) goto done;
    if (request.explicit_publish) {
        const char *after_parameters[3];
        size_t after_length;
        const char *after_json;
        if (!native_mixed_publish_enabled()) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "explicit after_render requires native-only publication batch mode");
            goto done;
        }
        if (request.automatic) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "explicit after_render payload requires runtime_profile=false");
            goto done;
        }
        if (!vr_subtitle_asset_digest(tx, root, request.task_id, "video_raw",
                                      request.raw_key, raw_sha, error)) goto done;
        after_parameters[0] = request.after_render_publish_json;
        after_parameters[1] = request.raw_key;
        after_parameters[2] = raw_sha;
        if (!vr_db_transaction_query(tx, explicit_after_render_sql, 3,
                                     after_parameters, &config, error)) goto done;
        after_json = vr_db_result_value(config, 0U, 0U, &after_length);
        if (after_json == NULL || (after_render_overrides = malloc(after_length + 1U)) == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to serialize after_render subtitle settings");
            goto done;
        }
        memcpy(after_render_overrides, after_json, after_length + 1U);
        vr_db_result_free(config);
        config = NULL;
    }
    if (request.after_render && !request.automatic && !request.explicit_publish) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "after_render runtime profile requires automatic subtitle execution");
        goto done;
    }
    if ((action_mode != 2 && !request.selective &&
         !vr_subtitle_resume_prepare(tx, root, &request, &plan, error)) ||
        !vr_db_transaction_query(tx, guard_sql, 1, task, &row, error)) goto done;
    if (action_mode == 4 && plan != NULL && bulk_guard != NULL &&
        bulk_guard->old_job_id != NULL) {
        vr_db_result_free(row);
        row = NULL;
        if (!vr_db_transaction_query(tx, plan_owner_sql, 2,
                (const char *const[]){plan, bulk_guard->old_job_id},
                &row, error)) goto done;
        const char *matches = vr_db_result_value(row, 0U, 0U, NULL);
        if (matches == NULL || strcmp(matches, "t") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "subtitle checkpoint belongs to an older request");
            goto done;
        }
        vr_db_result_free(row);
        row = NULL;
        if (!vr_db_transaction_query(tx, guard_sql, 1, task, &row, error)) goto done;
    }
    if ((action_mode == 0 || action_mode == 4) && !request.selective && plan == NULL &&
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     action_mode == 4 && bulk_guard != NULL && bulk_guard->old_job_id != NULL
                         ? "existing subtitle lacks a verified resume checkpoint"
                         : action_mode == 4
                             ? "subtitle history is missing; verify existing SRT before restarting"
                             : "existing subtitles cannot be silently reused as a new V1 subtitle job");
        goto done;
    }
    if (!rust_owned) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2-owned task not found");
        goto done;
    }
    if (strcmp(vr_db_result_value(row, 0U, 1U, NULL), "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "a queued, successful or uncertain publication blocks restart; verify external outcome first");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    const char *overrides = NULL;
    if (request.selective) {
        overrides = selective_overrides;
    } else if (action_mode == 2) {
        overrides = action_overrides;
    } else if (action_mode == 3) {
        if (!vr_db_transaction_query(tx, resume_action_sql, 1,
                (const char *const[]){plan}, &config, error)) goto done;
        overrides = vr_db_result_value(config, 0U, 0U, NULL);
        if (overrides == NULL) goto done;
    } else {
        if (!vr_db_transaction_query(tx, configuration_sql, 7, (const char *const[]){
                request.automatic ? "true" : "false", request.resume ? "true" : "false",
                request.subtitle, request.render, plan, after_render_overrides,
                action_mode == 4 ? "true" : "false"}, &config, error)) goto done;
        overrides = vr_db_result_value(config, 0U, 0U, NULL);
        if (overrides == NULL) goto done;
    }
    if (action_mode != 2 && !check_subtitle_overrides_limit(overrides, error)) goto done;
    const char *parameters[] = {request.task_id, overrides};
    if (action_mode==0 ? !vr_standalone_latest(tx, request.task_id, overrides, &row, error) :
        !vr_db_transaction_query(tx, latest_sql, 2, parameters, &row, error)) goto done;
    bool existing = false;
    if (vr_db_result_rows(row) == 1U) {
        const char *state = vr_db_result_value(row, 0U, 1U, NULL);
        const char *stage = vr_db_result_value(row, 0U, 2U, NULL);
        if (strcmp(state, "unknown") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "uncertain external workflow must be reconciled first");
            goto done;
        }
        if (strcmp(state, "running") == 0 && stage != NULL && strcmp(stage, "subtitle") == 0) {
            bool settings_match=false;
            if (action_mode==0) {
                if(!vr_standalone_prior(row,true,&settings_match,error))goto done;
            } else settings_match=strcmp(vr_db_result_value(row,0U,3U,NULL),"t")==0;
            if (!settings_match) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "same stage already running with different settings; cannot mutate an active generation");
                goto done;
            }
            memcpy(flow_id, vr_db_result_value(row, 0U, 0U, NULL), sizeof(flow_id));
            existing = true;
        } else if (strcmp(state, "running") == 0 || strcmp(state, "paused") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another workflow is active or paused; stop or resume it before restarting");
            goto done;
        } else if (action_mode==0&&!vr_standalone_prior(row,false,NULL,error))goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (existing && action_mode != 0 && action_mode != 1 && action_mode != 2) {
        if (!vr_db_transaction_query(tx, existing_job_sql, 2,
                (const char *const[]){flow_id, action_mode == 2 ? "2" :
                                      action_mode == 3 ? "3" : "0"}, &row, error)) goto done;
        const char *state = vr_db_result_value(row, 0U, 0U, NULL);
        if (state == NULL) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "native subtitle stage not durably queued");
            goto done;
        }
        if (strcmp(state, "pending") != 0 && strcmp(state, "awaiting") != 0 &&
            strcmp(state, "running") != 0 && strcmp(state, "succeeded") != 0 && strcmp(state, "failed") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "%s", strcmp(state, "unknown") == 0 ?
                         "subtitle result is uncertain; do not reschedule" : "native subtitle stage is not schedulable");
            goto done;
        }
    } else if (!existing) {
        if (action_mode != 0) {
            if (!vr_db_transaction_query(tx, has_raw_sql, 1, task, &row, error)) goto done;
            if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "stage subtitle requires an existing V2 video_raw asset");
                goto done;
            }
            vr_db_result_free(row);
            row = NULL;
        }
        if(action_mode==0) {
            if(!vr_standalone_insert(tx,request.task_id,overrides,request.selective,&row,error))goto done;
        } else if (!vr_db_transaction_query(tx, insert_sql, 4,
                (const char *const[]){request.task_id, overrides,
                                      request.selective ? "1" : action_mode == 2 ? "2" :
                                      action_mode == 3 ? "3" : "0",
                                      (action_mode == 1 || action_mode == 2) ? "true" : "false"},
                &row, error)) goto done;
    }
    if(action_mode==0) {
        /* The standalone scheduler returns a durable workflow only after
         * commit; its separate WorkflowInfo and job lookup are authoritative. */
        if(!existing) {
            const char *id=vr_db_result_value(row,0U,0U,NULL);
            if(!id||strlen(id)!=36U){vr_error_set(error,VR_ERROR_INTERNAL,"standalone workflow result unavailable");goto done;}
            memcpy(flow_id,id,sizeof(flow_id));
        }
        vr_db_result_free(row);row=NULL;
        bool committed=vr_db_transaction_commit(tx,error);tx=NULL;
        if(committed)code=vr_standalone_receipt(database,flow_id,request.selective,response,error);
        goto done;
    }
    if (action_mode == 1 || action_mode == 2) {
        /* Rust restart_at commits before reading the latest subtitle receipt.
         * Preserve the exact accepted workflow even if a stage changes state. */
        if (!existing) {
            const char *id = vr_db_result_value(row, 0U, 1U, NULL);
            if (id == NULL || strlen(id) != 36U) {
                vr_error_set(error, VR_ERROR_INTERNAL, action_mode == 1
                             ? "selective workflow result unavailable" : "native workflow result unavailable");
                goto done;
            }
            memcpy(flow_id, id, sizeof(flow_id));
        }
        vr_db_result_free(row);
        row = NULL;
        bool committed = vr_db_transaction_commit(tx, error);
        tx = NULL;
        if (!committed) goto done;
        if (action_mode == 2) {
            /* scheduler.restart_at returns workflow() before response().
             * Match missing workflow and its Chrono decode boundary, even
             * when the accepted generation already committed. */
            if (!vr_db_query_params(database, action_workflow_sql, 1,
                    (const char *const[]){flow_id}, &row, error)) goto done;
            if (vr_db_result_rows(row) != 1U) {
                vr_error_set(error, VR_ERROR_NOT_FOUND, "workflow %s", flow_id);
                goto done;
            }
            const char *guard = vr_db_result_value(row, 0U, 0U, NULL);
            if (guard == NULL || strcmp(guard, "ok") != 0) {
                vr_error_set(error, VR_ERROR_INTERNAL, "manual subtitle workflow timestamps cannot decode as Chrono UTC");
                goto done;
            }
            vr_db_result_free(row);
            row = NULL;
        }
        if (!vr_db_query_params(database, existing_job_sql, 2,
                (const char *const[]){flow_id, action_mode == 2 ? "2" : "0"}, &row, error)) goto done;
        const char *state = vr_db_result_value(row, 0U, 0U, NULL);
        if (state == NULL) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, action_mode == 1
                         ? "selective subtitle stage not queued" : "new V2 workflow has no stage job");
            goto done;
        }
        if (action_mode == 1 && strcmp(state, "pending") != 0 && strcmp(state, "awaiting") != 0 &&
            strcmp(state, "running") != 0 && strcmp(state, "succeeded") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "subtitle stage state %s not ready", state);
            goto done;
        }
        if (reply(row, 1U, response, error)) code = 200;
        goto done;
    }
    if (!reply(row, existing ? 1U : 0U, response, error)) goto done;
    bool committed = vr_db_transaction_commit(tx, error);
    tx = NULL;
    if (committed) code = 200;
done:
    vr_db_result_free(row);
    vr_db_result_free(config);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    free(plan);
    free(selective_overrides);
    free(after_render_overrides);
    vr_subtitle_request_free(&request);
    if (code != 200) {
        free(*response);
        *response = NULL;
        if (code == 500) code = error_status(error);
    }
    return code;
}

int vr_subtitle_job_create(vr_db_pool *database, const char *root, const char *body,
                           size_t length, char **response, vr_error *error) {
    char *normalized=NULL;size_t n=0U;*response=NULL;
    if(!vr_standalone_normalize(body,length,&normalized,&n,error))return error_status(error);
    int status=subtitle_job_create(database,root,normalized,n,0,NULL,NULL,response,error);
    free(normalized);return status;
}

int vr_subtitle_retranslate_action(vr_db_pool *database, const char *root,
                                   const char *task_id, const char *body,
                                   size_t length, char **response, vr_error *error) {
    static const char request_sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'runtime_profile',false,"
        "'input',jsonb_build_object('type','storage','key','v2/raw/'||$1::text||'/selective-action.mp4'),"
        "'selective_retranslate',jsonb_build_object('indices',$2::jsonb))::text";
    vr_json_document *document = NULL;
    vr_db_result *row = NULL;
    char *indices = NULL, *request_body = NULL;
    int status = 500;
    *response = NULL;
    if (!vr_json_parse(body, length, 2U * 1024U * 1024U, &document, error)) return 400;
    vr_json_value root_value = vr_json_root_value(document);
    vr_json_value values = vr_json_object_get_value(document, root_value, "indices");
    if (!vr_json_value_is_object(document, root_value) || !vr_json_value_is_array(document, values)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "indices must contain 1..5000 entries");
        status = 400;
        goto done;
    }
    if (!selective_indices_are_integers(document, values, error)) {
        status = 400;
        goto done;
    }
    size_t index_length = 0U;
    if (!vr_json_value_write(document, values, 1024U * 1024U,
                             &indices, &index_length, error)) {
        status = 400;
        goto done;
    }
    (void)index_length;
    if (!vr_db_query_params(database, request_sql, 2,
            (const char *const[]){task_id, indices}, &row, error)) goto done;
    size_t request_length;
    const char *serialized = vr_db_result_value(row, 0U, 0U, &request_length);
    request_body = malloc(request_length + 1U);
    if (serialized == NULL || request_body == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize selective subtitle request");
        goto done;
    }
    memcpy(request_body, serialized, request_length + 1U);
    status = subtitle_job_create(database, root, request_body, request_length, 1, NULL,
                                 NULL, response, error);
done:
    vr_db_result_free(row);
    vr_json_document_free(document);
    free(indices);
    free(request_body);
    return status;
}

/* The V1 automatic handoff is an admission action, not subtitle execution.
 * It selects an existing stage before calling the ordinary restart fence
 * and inherits only the original allowed configuration fields. */
static bool handoff_complete(const char *detail,char **response,vr_error *error) {
    char text[192];
    int length=snprintf(text,sizeof(text),
        "{\"status\":\"complete\",\"job_id\":null,\"job_kind\":null,\"detail\":\"%s\"}",detail);
    if (length<0 || (size_t)length>=sizeof(text) ||
        !(*response=malloc((size_t)length+1U))) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to serialize stage handoff");return false;
    }
    memcpy(*response,text,(size_t)length+1U);return true;
}

static bool handoff_bool(vr_db_pool *database,vr_db_transaction *tx,const char *sql,
                         int count,const char *const params[],bool *yes,vr_error *error) {
    vr_db_result *row=NULL;
    bool okay=tx?vr_db_transaction_query(tx,sql,count,params,&row,error)
                :vr_db_query_params(database,sql,count,params,&row,error);
    if (okay) {
        const char *value=vr_db_result_value(row,0U,0U,NULL);
        okay=value && (!strcmp(value,"t") || !strcmp(value,"f"));
        if (okay) *yes=!strcmp(value,"t");
        else vr_error_set(error,VR_ERROR_INTERNAL,"invalid stage handoff predicate");
    }
    vr_db_result_free(row);return okay;
}

static const char stage_restart_publish_fence[]=
    "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND ("
    " (stage='publish' AND (state IN ('pending','running','awaiting','unknown')"
    " OR (state='succeeded' AND COALESCE(result->>'skipped','')='')))"
    " OR (stage='sau_publish' AND state IN ('queued','dispatching','accepted','submitted','published','unknown'))))"
    " OR (EXISTS(SELECT 1 FROM operation_inbox i WHERE i.task_id=$1::uuid"
    " AND i.runtime_engine='rust-task-cutover' AND i.status='completed')"
    " AND EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    " (state::text IN ('draft','submitting','submitted','published','unknown')"
    " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
    " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))";

int vr_auto_subtitle_handoff(vr_db_pool *database,const char *task_id,
                             char **response,vr_error *error) {
    static const char assets_sql[]="SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text=$2)";

    /* Rust only removes names from an object; legacy scalar/array/null
     * configuration values remain unchanged (no object coercion). */
    static const char insert_sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows"
        " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) AS config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running',$2,"
        " CASE WHEN jsonb_typeof(config)='object' THEN config -"
        " (ARRAY['source_recovery','manual_download_only','manual_download_enqueued','p1_first',"
        " 'parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[]"
        " || CASE WHEN $2='subtitle' THEN ARRAY['after_render_publish','after_render_input','subtitle_resume_plan']::text[]"
        " ELSE ARRAY[]::text[] END) ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,$2,generation,'vr2:'||id::text||':'||$2||':'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status=(CASE WHEN $2='subtitle' THEN 'downloaded' ELSE 'subtitle_ready' END)::task_status,"
        " error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage',$2::text)"
        " FROM workflow) SELECT id::text FROM workflow";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    const char *value,*stage;
    char workflow[37];
    bool yes=false,has_srt=false,create=true;
    int status=500;
    if (!database || !task_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (!vr_db_query_params(database,
        "SELECT upper(status::text) FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED")) {
        if (handoff_complete("task already published",response,error)) status=200;
        goto done;
    }
    if (!strcmp(value,"CANCELED")) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"task is stopped; resume it before continuing");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,NULL,assets_sql,2,(const char *const[]){task_id,"video_final"},&yes,error)) goto done;
    if (yes) {
        if (handoff_complete("final video already exists",response,error)) status=200;
        goto done;
    }
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('status',CASE WHEN j.state='pending' THEN 'queued' ELSE 'running' END,"
        " 'job_id',j.id,'job_kind',j.stage,'detail','reused active V2 stage job')::text"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.stage IN ('subtitle','render')"
        " AND j.state IN ('pending','running','awaiting') AND w.state='running'"
        " ORDER BY w.generation DESC,j.created_at DESC LIMIT 1",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        if (reply(row,0U,response,error)) status=200;
        goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,NULL,assets_sql,2,(const char *const[]){task_id,"subtitle_srt"},&has_srt,error)) goto done;
    stage=has_srt?"render":"subtitle";
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED") || !strcmp(value,"CANCELED") || !strcmp(value,"PUBLISHING")) {
        char message[96];
        (void)snprintf(message,sizeof(message),"task status %s forbids stage restart",value);
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,message);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE",1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        const char *state=vr_db_result_value(row,0U,1U,NULL);
        const char *current=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !current) goto done;
        if (!strcmp(state,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(current,stage)) {
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,assets_sql,2,(const char *const[]){task_id,"video_raw"},&yes,error)) goto done;
        if (!yes) {
            char message[96];
            (void)snprintf(message,sizeof(message),"stage %s requires an existing V2 video_raw asset",stage);
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,message);goto done;
        }
        if (has_srt) {
            if (!handoff_bool(database,tx,assets_sql,2,(const char *const[]){task_id,"subtitle_srt"},&yes,error)) goto done;
            if (!yes) {
                status=409;vr_error_set(error,VR_ERROR_CONFLICT,"requested stage needs a translated SRT");goto done;
            }
        }
        if (!vr_db_transaction_query(tx,insert_sql,2,(const char *const[]){task_id,stage},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    /* Original response reads the real stage job after commit, not a
     * synthetic success; it may already have changed state. */
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('status',CASE WHEN state='pending' THEN 'queued' ELSE state END,"
        " 'job_id',id,'job_kind',stage,'detail','native V2 stage handoff scheduled')::text"
        " FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage=$2 ORDER BY created_at DESC LIMIT 1",
        2,(const char *const[]){workflow,stage},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"new V2 workflow has no stage job");goto done;
    }
    if (reply(row,0U,response,error)) status=200;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

/* Original V1 automatic publish route is admission only. Settings are
 * raw effective JSON, not normalized profile UI defaults. */
int vr_auto_publish_admission(vr_db_pool *database,const char *task_id,const char *dubbing_job_id,
                              bool native_bilibili,char **response,vr_error *error) {
    static const char *const platforms[]={"bilibili","douyin","xiaohongshu","kuaishou"};
    static const char profile_sql[]=
        "WITH p AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) AS v),"
        " c AS (SELECT COALESCE((SELECT configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),'{}'::jsonb) AS v)"
        " SELECT COALESCE(CASE WHEN jsonb_typeof(c.v->'auto_publish')='boolean' THEN (c.v->>'auto_publish')::boolean END,"
        " CASE WHEN jsonb_typeof(p.v->'auto_publish')='boolean' THEN (p.v->>'auto_publish')::boolean END,true),"
        " COALESCE(c.v->'auto_publish_platforms',p.v->'auto_publish_platforms','[]'::jsonb)::text FROM p,c";
    static const char insert_sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','publish',CASE WHEN jsonb_typeof(config)='object' THEN"
        " (config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued','after_render_publish','after_render_input',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[])"
        " ||jsonb_build_object('auto_publish',true,'auto_publish_platforms',$2::jsonb,'auto_publish_dubbing_job_id',$3::uuid)"
        " ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'publish',generation,'vr2:'||id::text||':publish:'||generation::text,'{}'::jsonb,1,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status='rendered',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage','publish')"
        " FROM workflow) SELECT id::text FROM workflow";
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    vr_json_document *list=NULL;
    bool found[4]={false},enabled=false,yes=false,create=true;
    unsigned count=0;
    char selected[64]="[",workflow[37];
    size_t pos=1U,length=0U;
    const char *value,*early=NULL,*early_state=NULL;
    int status=500;
    if (!database || !task_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (!vr_db_query_params(database,
        "SELECT upper(status::text) FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED")) {
        early_state="complete";early="task already published";goto early_reply;
    }
    if (!strcmp(value,"CANCELED") || !strcmp(value,"PUBLISHING")) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"task already stopped or publishing; no automatic replay");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,profile_sql,1,(const char *const[]){task_id},&row,error)) goto done;
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    enabled=!strcmp(value,"t");
    value=vr_db_result_value(row,0U,1U,&length);
    if (!value || !vr_json_parse(value,length,2U*1024U*1024U,&list,error)) goto done;
    vr_db_result_free(row);row=NULL;
    vr_json_value root=vr_json_root_value(list);
    if (!vr_json_value_is_array(list,root)) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"auto_publish_platforms must be an array");goto done;
    }
    size_t items=vr_json_value_size(list,root);
    if (items>4U) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"too many auto publish platform targets");goto done;
    }
    for (size_t i=0;i<items;++i) {
        if (!vr_json_value_is_string(list,vr_json_array_get_value(list,root,i),&value,&length)) {
            status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid auto publish platform");goto done;
        }
        size_t p=0;
        for (;p<4U;p++) if (length==strlen(platforms[p]) && !memcmp(value,platforms[p],length)) break;
        if (p==4U) {
            status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unknown auto publish platform");goto done;
        }
        if (!found[p]) {
            int n=snprintf(selected+pos,sizeof(selected)-pos,"%s\"%s\"",count?",":"",platforms[p]);
            if (n<0 || (size_t)n>=sizeof(selected)-pos-1U) goto done;
            pos+=(size_t)n;found[p]=true;count++;
        }
    }
    selected[pos++]=']';selected[pos]='\0';
    if (!enabled || !count) {
        early_state="skipped";
        early=!enabled?"automatic publishing disabled":"no automatic publishing platforms selected";goto early_reply;
    }
    if ((count!=1U || !found[0]) && !native_mixed_publish_enabled()) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,
            "automatic publish cannot silently drop unfinished Douyin/Xiaohongshu/Kuaishou targets");goto done;
    }
    if (found[0]) {
        if (!native_bilibili) goto disabled;
        if (!handoff_bool(database,NULL,
            "SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean'"
            " THEN (value_json->>'bilibili')::boolean END FROM app_settings WHERE key='publish.platforms'),true)",
            0,NULL,&yes,error)) goto done;
        if (!yes) goto disabled;
    }
    if (dubbing_job_id) {
        if (!found[0]) {
            status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"P2 requires a Bilibili target");goto done;
        }
        if (!handoff_bool(database,NULL,
            "SELECT EXISTS(SELECT 1 FROM vr2_dubbing_runs r JOIN vr2_jobs j ON j.id=r.job_id"
            " JOIN assets a ON a.task_id=r.task_id AND a.storage_key=r.output_video_key AND a.kind='video_dubbed'::asset_kind"
            " WHERE r.job_id=$1::uuid AND r.task_id=$2::uuid AND r.model_status='succeeded' AND j.state='succeeded'"
            " AND r.output_video_key=(SELECT a2.storage_key FROM assets a2 WHERE a2.task_id=$2::uuid"
            " AND a2.kind='video_dubbed'::asset_kind ORDER BY a2.created_at DESC LIMIT 1))",
            2,(const char *const[]){dubbing_job_id,task_id},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"automatic P2 requires the selected successful V2 YouDub job and latest dubbed video");goto done;
        }
    }
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED") || !strcmp(value,"CANCELED") || !strcmp(value,"PUBLISHING")) {
        char message[96];
        (void)snprintf(message,sizeof(message),"task status %s forbids stage restart",value);
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,message);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage,COALESCE(configuration->'auto_publish'='true'::jsonb,false)"
        " AND COALESCE(configuration->'auto_publish_platforms'=$2::jsonb,false)"
        " AND (configuration->'auto_publish_dubbing_job_id') IS NOT DISTINCT FROM COALESCE(to_jsonb($3::uuid),'null'::jsonb)"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        3,(const char *const[]){task_id,selected,dubbing_job_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        const char *state=vr_db_result_value(row,0U,1U,NULL),*stage=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !stage) goto done;
        if (!strcmp(state,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(stage,"publish")) {
            value=vr_db_result_value(row,0U,3U,NULL);
            if (!value) goto done;
            if (strcmp(value,"t")) {
                status=409;vr_error_set(error,VR_ERROR_CONFLICT,
                    "same stage already running with different settings; cannot mutate an active generation");goto done;
            }
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,
            "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text IN ('video_final','video_raw'))",
            1,(const char *const[]){task_id},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"stage publish requires an existing V2 video_final asset");goto done;
        }
        if (!handoff_bool(database,tx,
            "SELECT EXISTS(SELECT 1 FROM vr2_publish_meta WHERE task_id=$1::uuid)"
            " OR COALESCE((SELECT configuration->'publish'->'bilibili' IS NOT NULL FROM vr2_workflows"
            " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),false)",
            1,(const char *const[]){task_id},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"manual publication requires validated Bilibili metadata");goto done;
        }
        if (!vr_db_transaction_query(tx,insert_sql,3,(const char *const[]){task_id,selected,dubbing_job_id},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('status',state,'job_id',id,'detail','automatic native publish stage scheduled')::text"
        " FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='publish' ORDER BY created_at DESC LIMIT 1",
        1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"new V2 workflow has no stage job");goto done;
    }
    if (reply(row,0U,response,error)) status=200;
    goto done;
disabled:
    status=409;vr_error_set(error,VR_ERROR_CONFLICT,"native Bilibili publishing disabled");goto done;
early_reply: {
        char text[200];int n=snprintf(text,sizeof(text),"{\"status\":\"%s\",\"detail\":\"%s\"}",early_state,early);
        if (n>=0 && (size_t)n<sizeof(text) && (*response=malloc((size_t)n+1U))) {
            memcpy(*response,text,(size_t)n+1U);status=200;
        }
    }
done:
    vr_db_result_free(row);vr_json_document_free(list);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

/* Automatic P2 is independent of publish policy. This route only queues
 * durable jobs and never invokes the configured YouDub/Echo runtime. */
int vr_auto_dubbing_admission(vr_db_pool *database,const char *task_id,bool runtime_configured,
                              char **response,vr_error *error) {
    static const char insert_sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','dubbing',CASE WHEN jsonb_typeof(config)='object' THEN"
        " (config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[])"
        " ||'{\"auto_dub_p2\":true,\"dubbing\":{\"enabled\":true},\"auto_publish\":false,\"auto_publish_platforms\":[]}'::jsonb"
        " ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'dubbing',generation,'vr2:'||id::text||':dubbing:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status='rendered',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage','dubbing')"
        " FROM workflow) SELECT id::text FROM workflow";
    static const char asset_sql[]="SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text=$2)";
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    bool youtube=false,allowed=false,yes=false,has_subtitle=false,create=true;
    const char *value,*skip_reason=NULL;
    char workflow[37];
    int status=500;
    if (!database || !task_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (!vr_db_query_params(database,
        "SELECT source_type::text,upper(status::text) FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    youtube=!strcmp(value,"youtube");
    value=vr_db_result_value(row,0U,1U,NULL);
    if (!value) goto done;
    allowed=strcmp(value,"CANCELED") && strcmp(value,"PUBLISHED") && strcmp(value,"PUBLISHING");
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,NULL,
        "SELECT COALESCE((SELECT value_json->'auto_dub_p2'='true'::jsonb FROM app_settings"
        " WHERE key='subtitle.auto_profile'),false)",0,NULL,&yes,error)) goto done;
    if (!yes) {skip_reason="automatic P2 is disabled";goto skipped;}
    if (!vr_db_query_params(database,"SELECT runtime_origin FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'",
        1,(const char *const[]){task_id},&row,error)) goto done;
    value=vr_db_result_value(row,0U,0U,NULL);
    /* In the original SQLx query_scalar<String>, SQL NULL is a decoding
     * error for an existing Rust row, not an absent row. */
    if (vr_db_result_rows(row)>0U && !value) goto done;
    if (!youtube || !value || strcmp(value,"youtube_auto")) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"automatic P2 requires an automatic YouTube task");goto done;
    }
    if (!allowed) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"task state forbids a new dubbing stage");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,
        "SELECT COALESCE(result->'no_speech'='true'::jsonb,false) FROM vr2_jobs WHERE task_id=$1::uuid AND stage='subtitle'"
        " AND state='succeeded' ORDER BY generation DESC,created_at DESC LIMIT 1",
        1,(const char *const[]){task_id},&row,error)) goto done;
    has_subtitle=vr_db_result_rows(row)>0U;
    value=vr_db_result_value(row,0U,0U,NULL);
    if (has_subtitle && value && !strcmp(value,"t")) {
        skip_reason="no speech: no P2 voiceover needed";goto skipped;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,NULL,
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)"
        " AND EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt'::asset_kind)",
        1,(const char *const[]){task_id},&yes,error)) goto done;
    if (!has_subtitle || !yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"automatic P2 needs Chinese subtitles and source video");goto done;
    }
    if (!runtime_configured) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"native YouDub runtime is not configured");goto done;
    }
    if (!vr_db_query_params(database,
        "SELECT state,jsonb_build_object('status',CASE WHEN state='succeeded' THEN 'succeeded' ELSE 'queued' END,"
        " 'detail',CASE WHEN state='succeeded' THEN 'existing YouDub result ready' ELSE 'existing YouDub stage reused' END,"
        " 'dubbing_job_id',id)::text FROM vr2_jobs WHERE task_id=$1::uuid AND stage='dubbing'"
        " ORDER BY generation DESC,created_at DESC LIMIT 1",1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value) goto done;
        if (!strcmp(value,"pending") || !strcmp(value,"running") || !strcmp(value,"awaiting") || !strcmp(value,"succeeded")) {
            if (reply(row,1U,response,error)) status=200;
            goto done;
        }
        if (!strcmp(value,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"YouDub result uncertain: no automatic replay");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED") || !strcmp(value,"CANCELED") || !strcmp(value,"PUBLISHING")) {
        char message[96];
        (void)snprintf(message,sizeof(message),"task status %s forbids stage restart",value);
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,message);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage,COALESCE(configuration->'auto_dub_p2'='true'::jsonb,false)"
        " AND COALESCE(configuration->'dubbing'='{\"enabled\":true}'::jsonb,false)"
        " AND COALESCE(configuration->'auto_publish'='false'::jsonb,false)"
        " AND COALESCE(configuration->'auto_publish_platforms'='[]'::jsonb,false)"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        const char *state=vr_db_result_value(row,0U,1U,NULL),*stage=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !stage) goto done;
        if (!strcmp(state,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(stage,"dubbing")) {
            value=vr_db_result_value(row,0U,3U,NULL);
            if (!value) goto done;
            if (strcmp(value,"t")) {
                status=409;vr_error_set(error,VR_ERROR_CONFLICT,
                    "same stage already running with different settings; cannot mutate an active generation");goto done;
            }
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,asset_sql,2,(const char *const[]){task_id,"video_raw"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"stage dubbing requires an existing V2 video_raw asset");goto done;
        }
        if (!handoff_bool(database,tx,asset_sql,2,(const char *const[]){task_id,"subtitle_srt"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"requested stage needs a translated SRT");goto done;
        }
        if (!vr_db_transaction_query(tx,insert_sql,1,(const char *const[]){task_id},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('status','queued','detail','native YouDub stage scheduled','dubbing_job_id',id)::text"
        " FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='dubbing' ORDER BY created_at DESC LIMIT 1",
        1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"YouDub stage was not persisted");goto done;
    }
    if (reply(row,0U,response,error)) status=200;
    goto done;
skipped: {
        char text[200];int n=snprintf(text,sizeof(text),"{\"status\":\"skipped\",\"detail\":\"%s\",\"dubbing_job_id\":null}",skip_reason);
        if (n>=0 && (size_t)n<sizeof(text) && (*response=malloc((size_t)n+1U))) {
            memcpy(*response,text,(size_t)n+1U);status=200;
        }
    }
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

/* UUID v5 uses RFC 4122's OID namespace and historical workflow identity,
 * never a random job ID. The provider pin is an immutable retry choice. */
static bool dubbing_pin_key(const char *workflow,char key[96]) {
    static const unsigned char oid[16]={0x6b,0xa7,0xb8,0x12,0x9d,0xad,0x11,0xd1,0x80,0xb4,0x00,0xc0,0x4f,0xd4,0x30,0xc8};
    static const char prefix[]="VideoRoll-v2-YouDub:";
    static const char hex[]="0123456789abcdef";
    unsigned char input[sizeof(oid)+sizeof(prefix)-1U+36U],digest[EVP_MAX_MD_SIZE];
    unsigned int length=0;
    if (strlen(workflow)!=36U) return false;
    memcpy(input,oid,sizeof(oid));
    memcpy(input+sizeof(oid),prefix,sizeof(prefix)-1U);
    memcpy(input+sizeof(oid)+sizeof(prefix)-1U,workflow,36U);
    if (EVP_Digest(input,sizeof(input),digest,&length,EVP_sha1(),NULL)!=1 || length!=20U) return false;
    digest[6]=(unsigned char)((digest[6]&0x0fU)|0x50U);
    digest[8]=(unsigned char)((digest[8]&0x3fU)|0x80U);
    char uuid[37];size_t pos=0U;
    for (size_t i=0;i<16U;i++) {
        if (i==4U||i==6U||i==8U||i==10U) uuid[pos++]='-';
        uuid[pos++]=hex[digest[i]>>4U];uuid[pos++]=hex[digest[i]&15U];
    }
    uuid[pos]='\0';
    (void)snprintf(key,96U,".videoroll-source-pins/%s.json",uuid);
    return true;
}

static bool dubbing_provider_value(const char *value,size_t length,char selected[9]) {
    if (length==7U && !memcmp(value,"voxcpm2",7U)) {
        memcpy(selected,"voxcpm2",8U);return true;
    }
    if (length==8U && !memcmp(value,"moss-tts",8U)) {
        memcpy(selected,"moss-tts",9U);return true;
    }
    return false;
}

/* serde_json's default recursion limit allows at most 127 open arrays
 * and objects (including ignored subtrees). Scan raw JSON iteratively
 * before yyjson, ignoring quoted delimiters and escaped characters. */
static bool dubbing_provider_depth_ok(const char *raw,size_t length) {
    unsigned depth=0U;
    bool quoted=false,escaped=false;
    for (size_t i=0U;i<length;++i) {
        const char c=raw[i];
        if (quoted) {
            if (escaped) escaped=false;
            else if (c=='\\') escaped=true;
            else if (c=='"') quoted=false;
        } else {
            if (c=='"') quoted=true;
            else if (c=='{' || c=='[') {if (++depth>127U) return false;}
            else if (c=='}' || c==']') {if (!depth) return false;--depth;}
        }
    }
    return true; /* syntax still validated by yyjson */
}

/* Both readers are read-only, bounded, no-follow for pin/control path
 * components under the configured root. Only true ENOENT may fall back. */
static bool dubbing_provider_file(const char *runtime,const char *key,bool pin,
                                  char selected[9],bool *missing,vr_error *error) {
    char *raw=NULL;
    size_t length=0U;
    vr_json_document *doc=NULL;
    bool okay=false;
    *missing=false;
    if (!vr_storage_read_file(runtime,key,1024U*1024U,&raw,&length,error)) {
        if (error->system_errno==ENOENT) {
            *missing=true;vr_error_clear(error);return true;
        }
        /* A malformed path/symlink/oversized file must never silently
         * select a different provider. No provider process runs here. */
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to read original YouDub provider file");
        return false;
    }
    const char *provider="voxcpm2";size_t n=7U;
    if (!dubbing_provider_depth_ok(raw,length) ||
        !vr_json_parse(raw,length,1024U*1024U,&doc,error)) {
        if (pin) {
            vr_error_set(error,VR_ERROR_CONFLICT,"YouDub source pin is invalid");goto done;
        }
        /* Original control file invalid JSON defaults to voxcpm2. */
        if (error->code==VR_ERROR_OUT_OF_MEMORY) goto done;
    } else {
        vr_json_value v=vr_json_object_get_last_value(doc,vr_json_root_value(doc),"tts_provider");
        const char *candidate=NULL;size_t candidate_length=0U;
        if (vr_json_value_is_string(doc,v,&candidate,&candidate_length)) {
            provider=candidate;n=candidate_length;
        }
    }
    if (!dubbing_provider_value(provider,n,selected)) {
        vr_error_set(error,VR_ERROR_CONFLICT,pin?"YouDub source pin has an unsupported TTS provider":
            "runtime has an unsupported YouDub TTS provider");goto done;
    }
    vr_error_clear(error);okay=true;
done:
    free(raw);vr_json_document_free(doc);return okay;
}

static bool dubbing_retry_provider(const char *runtime,const char *workflow,
                                   const char *fallback,size_t fallback_length,
                                   char provider[9],vr_error *error) {
    char key[96];bool missing=false;
    if (!dubbing_pin_key(workflow,key)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to derive original YouDub source pin");return false;
    }
    if (!dubbing_provider_file(runtime,key,true,provider,&missing,error)) return false;
    if (!missing) return true;
    if (fallback) {
        if (!dubbing_provider_value(fallback,fallback_length,provider)) {
            vr_error_set(error,VR_ERROR_CONFLICT,"workflow has an unsupported YouDub TTS provider");return false;
        }
        return true;
    }
    if (!dubbing_provider_file(runtime,"videoroll-control.json",false,provider,&missing,error)) return false;
    if (missing) memcpy(provider,"voxcpm2",8U);
    return true;
}

/* Only the existing retry route uses these proofs. Files are hashed before
 * transaction locks, with the existing no-follow/regular-file storage policy. */
typedef struct {
    const char *key;
    const char *role;
    char sha[65];
    uint64_t size;
} dubbing_retry_proof;

static const char *retry_string(const vr_json_document *doc,vr_json_value parent,const char *field) {
    const char *value=NULL;size_t n=0U;
    return vr_json_value_is_string(doc,vr_json_object_get_value(doc,parent,field),&value,&n) &&
        strlen(value)==n ? value : NULL;
}

static bool retry_hash_active(void *context,vr_error *error) {
    const atomic_bool *const *cancelled=context;
    if (*cancelled && atomic_load(*cancelled)) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"retry admission canceled");return false;
    }
    return true;
}

static int dubbing_retry_hash(const char *root,const char *key,const atomic_bool *cancelled,
                             char sha[65],uint64_t *size,vr_error *error) {
    if (!retry_hash_active(&cancelled,error)) return 503;
    uint64_t opened=0U;
    int fd=vr_storage_open_file(root,key,&opened,error);
    if (fd<0) {
        if (error->code==VR_ERROR_INVALID_ARGUMENT) return 400;
        /* Rust AssetRegistry::sha256 propagates missing/open/read as Io. */
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to hash retry artifact");return 500;
    }
    bool okay=vr_storage_fd_sha256_controlled(fd,sha,size,retry_hash_active,&cancelled,error);
    (void)close(fd);
    if (!okay) return cancelled && atomic_load(cancelled)?503:500;
    return 200;
}

static int dubbing_retry_receipt(vr_db_pool *database,const char *workflow,char **response,vr_error *error) {
    vr_db_result *row=NULL;int status=500;
    if (!vr_db_query_params(database,
        "SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at)"
        " OR NOT isfinite(updated_at) OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid' ELSE 'ok' END"
        " FROM vr2_workflows WHERE id=$1::uuid",1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow %s",workflow);goto done;
    }
    const char *value=vr_db_result_value(row,0U,0U,NULL);
    if (!value || strcmp(value,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"retry workflow timestamps cannot decode as Chrono UTC");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('job_id',id,'status',state)::text FROM vr2_jobs"
        " WHERE workflow_id=$1::uuid AND stage='dubbing' ORDER BY created_at DESC LIMIT 1",
        1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"new V2 workflow has no stage job");goto done;
    }
    if (reply(row,0U,response,error)) status=200;
done:
    vr_db_result_free(row);return status;
}

/* The caller already proved persisted identity and bounded complete Value.
 * The six proofs follow the exact original iteration order; no synthesis
 * fallback is possible after discovering a render execution. */
static int dubbing_retry_render(vr_db_pool *database,const char *root,const char *task,const char *job,
                                const char *execution,const char *workflow,const char *spec,
                                const atomic_bool *cancelled,char **response,vr_error *error) {
    static const char *const fields[]={"input_key","audio_key","ass_key","srt_key","voice_key","dubbing_source_srt_key"};
    static const char *const roles[]={"input","audio","ass","srt"};
    static const char *const refs[]={"input","dubbing_audio","dubbing_ass","dubbing_aligned_srt","dubbing_audio","source_srt"};
    static const char *const extra_sha[]={"voice_sha256","dubbing_source_srt_sha256"};
    static const char *const updates[]={
        "UPDATE vr2_workflows SET state='running',last_error=NULL,configuration=(configuration-'after_render_publish'-'after_render_input')"
        "||jsonb_build_object('auto_publish',false,'auto_publish_platforms','[]'::jsonb),updated_at=now() WHERE id=$1::uuid",
        "UPDATE vr2_jobs SET state='awaiting',last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=NULL,updated_at=now() WHERE id=$1::uuid",
        "UPDATE render_executions SET state='queued',attempt=0,worker_id=NULL,fence_token=NULL,lease_until=NULL,progress=0,"
        "metrics='{}',output_json='{}',error_message=NULL,log_tail=NULL,started_at=now(),finished_at=NULL,heartbeat_at=NULL,updated_at=now() WHERE id=$1::uuid",
        "UPDATE tasks SET status='rendered'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid"
    };
    vr_json_document *doc=NULL;vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    dubbing_retry_proof proof[6]={0};
    char prefix[96];int status=500;bool publication=false,eligible=false;
    const char *value,*state,*job_state;
    if (!vr_json_parse(spec,strlen(spec),2U*1024U*1024U,&doc,error)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"retry spec cannot decode as JSON Value");goto done;
    }
    vr_json_value top=vr_json_root_value(doc);
    vr_json_value request=vr_json_object_get_value(doc,top,"request");
    vr_json_value artifacts=vr_json_object_get_value(doc,top,"artifacts");
    int prefix_result=snprintf(prefix,sizeof(prefix),"v2/dubbing/%s/%s/",task,job);
    if (prefix_result<0 || (size_t)prefix_result>=sizeof(prefix)) goto done;
    for (size_t i=0U;i<6U;++i) {
        const char *key=retry_string(doc,request,fields[i]),*sha=NULL;
        int64_t size=0;
        if (!key || (i>0U && i<5U && strncmp(key,prefix,(size_t)prefix_result))) goto invalid;
        if (i<4U) {
            vr_json_value artifact=NULL;
            for (size_t a=0U;a<4U;++a) {
                vr_json_value candidate=vr_json_array_get_value(doc,artifacts,a);
                const char *rk=retry_string(doc,candidate,"role"),*sk=retry_string(doc,candidate,"storage_key");
                if (rk && sk && !strcmp(rk,roles[i]) && !strcmp(sk,key)) {artifact=candidate;break;}
            }
            if (!artifact || !vr_json_value_i64(doc,vr_json_object_get_value(doc,artifact,"size_bytes"),&size) || size<=0) goto invalid;
            sha=retry_string(doc,artifact,"sha256");
        } else sha=retry_string(doc,request,extra_sha[i-4U]);
        if (!sha) goto invalid;
        proof[i].key=key;proof[i].role=refs[i];
        int result=dubbing_retry_hash(root,key,cancelled,proof[i].sha,&proof[i].size,error);
        if (result!=200) {status=result;goto done;}
        if (strcmp(sha,proof[i].sha) || !proof[i].size ||
            (i<4U && proof[i].size!=(uint64_t)size)) goto invalid;
    }
    if (!retry_hash_active(&cancelled,error)) {status=503;goto done;}
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,
        "SELECT runtime_owner,status::text,error_code FROM tasks WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) goto done;
    value=vr_db_result_value(row,0U,0U,NULL);
    bool owner_ok=value && !strcmp(value,"rust");
    state=vr_db_result_value(row,0U,1U,NULL);value=vr_db_result_value(row,0U,2U,NULL);
    eligible=state && !strcmp(state,"failed") && value && !strcmp(value,"V2_REMOTE_RENDER_FAILED");
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE",1,(const char *const[]){task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) goto done;
    value=vr_db_result_value(row,0U,0U,NULL);state=vr_db_result_value(row,0U,1U,NULL);
    const char *stage=vr_db_result_value(row,0U,2U,NULL);
    bool flow_ok=value && !strcmp(value,workflow) && stage && !strcmp(stage,"dubbing");
    bool flow_running=state && !strcmp(state,"running"),flow_failed=state && !strcmp(state,"failed");
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT state,external_ticket FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid"
        " AND task_id=$3::uuid AND stage='dubbing' FOR UPDATE",3,
        (const char *const[]){job,workflow,task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) goto invalid;
    job_state=vr_db_result_value(row,0U,0U,NULL);value=vr_db_result_value(row,0U,1U,NULL);
    bool ticket_ok=value && !strcmp(value,execution);
    bool job_awaiting=job_state && !strcmp(job_state,"awaiting"),job_failed=job_state && !strcmp(job_state,"failed");
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT state,COALESCE(lease_until>now(),false),uploaded_asset_id IS NOT NULL,render_spec=$5::jsonb"
        " FROM render_executions WHERE id=$1::uuid AND job_id=$2::uuid AND task_id=$3::uuid AND workflow_id=$4::uuid"
        " AND runtime_engine='rust-v2' AND mode='dub_burn_in' FOR UPDATE",5,
        (const char *const[]){execution,job,task,workflow,spec},&row,error)) goto done;
    if (!vr_db_result_rows(row)) goto invalid;
    state=vr_db_result_value(row,0U,0U,NULL);value=vr_db_result_value(row,0U,3U,NULL);
    if (!state || !value || strcmp(value,"t") || !owner_ok || !flow_ok || !ticket_ok) goto invalid;
    /* Active replay deliberately precedes failed-state/lease/publication/ref checks. */
    if (flow_running && job_awaiting && (!strcmp(state,"queued") || !strcmp(state,"running") || !strcmp(state,"uploading"))) {
        vr_db_result_free(row);row=NULL;goto commit;
    }
    const char *live=vr_db_result_value(row,0U,1U,NULL),*uploaded=vr_db_result_value(row,0U,2U,NULL);
    if (!(eligible && flow_failed && job_failed && !strcmp(state,"failed") && live && uploaded &&
          !strcmp(live,"f") && !strcmp(uploaded,"f"))) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"P2 retry requires failed render without committed output or live lease");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,tx,
        "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text IN ('submitting','submitted','published','unknown')"
        " OR external_id IS NOT NULL OR external_url IS NOT NULL)) OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid"
        " AND stage='publish' AND (state IN ('pending','running','awaiting','unknown') OR (state='succeeded' AND COALESCE(result->>'skipped','')='')))",
        1,(const char *const[]){task},&publication,error)) goto done;
    if (publication) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"publication evidence blocks P2 retry");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT (SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1),"
        " (SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind::text='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1)",
        1,(const char *const[]){task},&row,error)) goto done;
    value=vr_db_result_value(row,0U,0U,NULL);const char *srt=vr_db_result_value(row,0U,1U,NULL);
    if (!value || strcmp(value,proof[0].key) || !srt || strcmp(srt,proof[5].key)) goto invalid;
    vr_db_result_free(row);row=NULL;
    for (size_t i=0U;i<6U;++i) {
        char size[32];(void)snprintf(size,sizeof(size),"%" PRIu64,proof[i].size);
        if (!retry_hash_active(&cancelled,error)) {status=503;goto done;}
        if (!vr_db_transaction_query(tx,
            "SELECT o.storage_key FROM storage_objects o WHERE o.storage_key=$1 AND o.state='live'"
            " AND o.checksum_sha256=$2 AND o.size_bytes=$3::bigint AND EXISTS(SELECT 1 FROM storage_object_refs r"
            " WHERE r.storage_key=o.storage_key AND r.owner_type='workflow' AND r.owner_id=$4::uuid AND r.role=$5) FOR UPDATE OF o",
            5,(const char *const[]){proof[i].key,proof[i].sha,size,workflow,proof[i].role},&row,error)) goto done;
        if (!vr_db_result_rows(row)) goto invalid;
        vr_db_result_free(row);row=NULL;
        if (!vr_db_transaction_query(tx,"UPDATE storage_objects SET retain_until=GREATEST(retain_until,now()+interval '2 days') WHERE storage_key=$1",
            1,(const char *const[]){proof[i].key},&row,error)) goto done;
        vr_db_result_free(row);row=NULL;
    }
    const char *const ids[]={workflow,job,execution,task};
    for (size_t i=0U;i<4U;++i) {
        if (!vr_db_transaction_query(tx,updates[i],1,&ids[i],&row,error)) goto done;
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_query(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,"
        "'render.p2_requeued',jsonb_build_object('execution_id',$3::uuid,'reuse_audio',true))",
        3,(const char *const[]){workflow,job,execution},&row,error)) goto done;
    vr_db_result_free(row);row=NULL;
commit:
    if (!retry_hash_active(&cancelled,error)) {status=503;goto done;}
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;status=dubbing_retry_receipt(database,workflow,response,error);goto done;
invalid:
    status=409;vr_error_set(error,VR_ERROR_CONFLICT,"P2 retry requires intact original audio handoff evidence");
done:
    vr_db_result_free(row);if (tx) vr_db_transaction_rollback(tx);
    vr_json_document_free(doc);return status;
}

/* Exactly one confirmed native single-part P1, with typed receipt proof.
 * No append intent or external operation is created in this handler. */
static int dubbing_retry_published(vr_db_transaction *tx,const char *task,char publication[37],vr_error *error) {
    vr_db_result *row=NULL;vr_json_document *doc=NULL;int status=500;bool blocked=false;
    if (!vr_db_transaction_query(tx,
        "SELECT j.id::text,CASE WHEN octet_length(j.result::text)<=2097152 THEN j.result::text END"
        " FROM vr2_jobs j JOIN publish_jobs p ON p.id=j.id AND p.task_id=j.task_id"
        " WHERE j.task_id=$1::uuid AND j.stage='publish' AND j.state='succeeded' AND p.platform::text='bilibili'"
        " AND p.state::text='published' AND j.result->>'native_bilibili'='true' AND j.result->>'confirmed'='true'"
        " AND j.result->>'parts'='1' AND p.bvid=j.result->>'bvid' AND p.aid::text=j.result->>'aid' LIMIT 2",
        1,(const char *const[]){task},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto invalid;
    const char *id=vr_db_result_value(row,0U,0U,NULL);size_t n=0U;
    const char *raw=vr_db_result_value(row,0U,1U,&n);
    if (!id || strlen(id)!=36U || !raw || n>2U*1024U*1024U ||
        !dubbing_provider_depth_ok(raw,n) || !vr_json_parse(raw,n,2U*1024U*1024U,&doc,error)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"retry publication receipt cannot decode as JSON Value");goto done;
    }
    vr_json_value result=vr_json_root_value(doc);
    bool native=false,confirmed=false;int64_t aid=0,parts=0;
    const char *bvid=retry_string(doc,result,"bvid");
    if (!vr_json_value_is_bool(doc,vr_json_object_get_value(doc,result,"native_bilibili"),&native) || !native ||
        !vr_json_value_is_bool(doc,vr_json_object_get_value(doc,result,"confirmed"),&confirmed) || !confirmed ||
        !vr_json_value_i64(doc,vr_json_object_get_value(doc,result,"parts"),&parts) || parts!=1 ||
        !vr_json_value_i64(doc,vr_json_object_get_value(doc,result,"aid"),&aid) || aid<=0 ||
        !bvid || strncmp(bvid,"BV",2U) || strlen(bvid)>32U) goto invalid;
    memcpy(publication,id,37U);
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(NULL,tx,
        "SELECT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'failed')"
        " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND state::text IN ('draft','submitting','unknown'))"
        " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage='publish' AND state IN ('pending','running','awaiting','unknown'))"
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid AND state NOT IN ('submitted','published','failed'))"
        " OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown'))",
        1,(const char *const[]){task},&blocked,error)) goto done;
    if (blocked) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another active or uncertain publication/workflow owns this task");goto done;
    }
    status=200;goto done;
invalid:
    status=409;vr_error_set(error,VR_ERROR_CONFLICT,"post-publication dubbing requires one confirmed native Bilibili P1");
done:
    vr_json_document_free(doc);vr_db_result_free(row);return status;
}

/* Bodyless native retry: render reuse first, otherwise scheduler admission. */
int vr_dubbing_retry_admission(vr_db_pool *database,const char *runtime,const char *root,const char *task_id,
                               const char *job_id,const atomic_bool *cancelled,char **response,vr_error *error) {
    static const char render_retry[]=
        "SELECT EXISTS(SELECT 1 FROM render_executions WHERE runtime_engine='rust-v2' AND mode='dub_burn_in'"
        " AND job_id=$1::uuid AND task_id=$2::uuid)";
    /* Original retry_render_only decodes the complete render_spec Value
     * then tests identity, model UUID and four-artifact shape before any
     * storage access. Read the exact bounded spec and detached identities. */
    static const char render_retry_initial[]=
        "SELECT CASE WHEN render_spec IS NULL THEN 'invalid'"
        " WHEN octet_length(render_spec::text)>2097152 THEN 'bounded'"
        " WHEN jsonb_path_exists(render_spec,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(render_spec,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid'"
        " WHEN jsonb_path_exists(render_spec,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded'"
        " ELSE 'ok' END,"
        " COALESCE(render_spec->'mode'='\"dub_burn_in\"'::jsonb"
        " AND render_spec->'task_id'=to_jsonb(task_id::text)"
        " AND render_spec->'render_job_id'=to_jsonb(job_id::text)"
        " AND CASE WHEN jsonb_typeof(render_spec->'artifacts')='array'"
        " THEN jsonb_array_length(render_spec->'artifacts')=4 ELSE false END,false)::text,"
        " CASE WHEN jsonb_typeof(render_spec#>'{request,dubbing_model_job_id}')='string'"
        " AND octet_length(render_spec#>>'{request,dubbing_model_job_id}') IN (32,36,38,45)"
        " THEN render_spec#>>'{request,dubbing_model_job_id}' END,"
        " id::text,workflow_id::text,CASE WHEN octet_length(render_spec::text)<=2097152 THEN render_spec::text END"
        " FROM render_executions WHERE runtime_engine='rust-v2' AND mode='dub_burn_in'"
        " AND job_id=$1::uuid AND task_id=$2::uuid";
    static const char insert_sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','dubbing',CASE WHEN jsonb_typeof(config)='object' THEN"
        " CASE WHEN $3::uuid IS NOT NULL THEN jsonb_build_object('manual_dub_operation_key',NULL,'auto_dub_p2',true,"
        " 'dubbing',jsonb_build_object('enabled',true),'auto_publish',false,'auto_publish_platforms','[]'::jsonb,"
        " 'post_publish_p2',$3::uuid,'post_publish_auto_append',COALESCE(config->'post_publish_auto_append'='true'::jsonb,false))"
        " ||CASE WHEN $4::boolean THEN '{\"parallel_echo\":true}'::jsonb ELSE '{}'::jsonb END ELSE"
        " (config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[])"
        " ||jsonb_build_object('manual_dub_operation_key',NULL,'auto_dub_p2',true,'dubbing',"
        " jsonb_build_object('enabled',true,'provider',$2::text),'auto_publish',false,'auto_publish_platforms','[]'::jsonb) END"
        " ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'dubbing',generation,'vr2:'||id::text||':dubbing:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status=(CASE WHEN $3::uuid IS NOT NULL THEN 'published' ELSE 'rendered' END)::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage','dubbing')"
        " FROM workflow) SELECT id::text FROM workflow";
    static const char assets_sql[]="SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text=$2)";
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    bool yes=false,create=true;
    char workflow[37],publication[37]={0},provider[9],fallback[9]={0};
    bool post_publish=false;
    bool has_fallback=false;
    const char *value,*state,*quality;
    size_t fallback_length=0U;
    int status=500;
    if (!database || !runtime || !root || !task_id || !job_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (cancelled && atomic_load(cancelled)) return 503;
    if (!vr_db_query_params(database,"SELECT id,"
        " CASE WHEN created_at IS NULL OR updated_at IS NULL"
        " OR NOT isfinite(created_at) OR NOT isfinite(updated_at) THEN 'invalid'"
        " WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    /* Rust read_task eagerly decodes timestamp fields before either branch. */
    const char *task_time=vr_db_result_value(row,0U,1U,NULL);
    if (!task_time || strcmp(task_time,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"retry task timestamps cannot decode as Chrono UTC");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,render_retry_initial,2,
        (const char *const[]){job_id,task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)>1U) goto done;
    if (vr_db_result_rows(row)==1U) {
        const char *guard=vr_db_result_value(row,0U,0U,NULL);
        if (!guard || strcmp(guard,"ok")) {
            if (guard && !strcmp(guard,"bounded")) goto render_only;
            vr_error_set(error,VR_ERROR_INTERNAL,"render-only retry spec cannot decode as serde JSON Value");goto done;
        }
        const char *identity=vr_db_result_value(row,0U,1U,NULL);
        size_t model_length=0U;
        const char *model=vr_db_result_value(row,0U,2U,&model_length);
        unsigned char model_uuid[16];
        if (!identity || strcmp(identity,"true") || !vr_agent_uuid_parse(model,model_length,model_uuid)) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"P2 retry requires intact original audio handoff evidence");goto done;
        }
        const char *execution_id=vr_db_result_value(row,0U,3U,NULL),*flow=vr_db_result_value(row,0U,4U,NULL);
        size_t spec_length=0U;const char *spec_value=vr_db_result_value(row,0U,5U,&spec_length);
        char execution[37],flow_id[37],*spec=NULL;
        if (!execution_id || strlen(execution_id)!=36U || !flow || strlen(flow)!=36U || !spec_value ||
            spec_length>2U*1024U*1024U || !(spec=malloc(spec_length+1U))) {
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to detach retry spec");goto done;
        }
        memcpy(execution,execution_id,37U);memcpy(flow_id,flow,37U);memcpy(spec,spec_value,spec_length+1U);
        vr_db_result_free(row);row=NULL;
        status=dubbing_retry_render(database,root,task_id,job_id,execution,flow_id,spec,cancelled,response,error);
        free(spec);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,
        "SELECT j.state,w.id::text,j.result#>>'{quality_review,status}',"
        " CASE WHEN jsonb_typeof(COALESCE(w.configuration#>'{dubbing,provider}',w.configuration#>'{dubbing,tts_provider}'))='string'"
        " THEN COALESCE(w.configuration#>'{dubbing,provider}',w.configuration#>'{dubbing,tts_provider}')#>>'{}' END"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.stage='dubbing'",
        2,(const char *const[]){job_id,task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 YouDub stage job not found");goto done;
    }
    state=vr_db_result_value(row,0U,0U,NULL);quality=vr_db_result_value(row,0U,2U,NULL);
    if (!state) goto done;
    if (strcmp(state,"failed") && (strcmp(state,"succeeded") || !quality || strcmp(quality,"needs_review"))) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"only a failed or quality-blocked native dubbing stage is retryable");goto done;
    }
    value=vr_db_result_value(row,0U,1U,NULL);
    if (!value || strlen(value)!=36U) goto done;
    memcpy(workflow,value,37U);
    value=vr_db_result_value(row,0U,3U,&fallback_length);
    has_fallback=value!=NULL;
    if (has_fallback) {
        /* Copy only possible allowed provider names. Longer invalid strings
         * use a zero-length invalid sentinel; a source pin can still win.
         * Never hold the PGresult's pool connection during filesystem IO. */
        if (fallback_length<sizeof(fallback)) memcpy(fallback,value,fallback_length);
        else fallback_length=0U;
    }
    vr_db_result_free(row);row=NULL;
    if (!dubbing_retry_provider(runtime,workflow,has_fallback?fallback:NULL,fallback_length,provider,error)) {
        status=error->code==VR_ERROR_CONFLICT?409:500;goto done;
    }
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    state=vr_db_result_value(row,0U,0U,NULL);
    if (!state) goto done;
    post_publish=!strcmp(state,"PUBLISHED");
    if (!strcmp(state,"CANCELED") || !strcmp(state,"PUBLISHING")) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"task status %s forbids stage restart",state);goto done;
    }
    vr_db_result_free(row);row=NULL;
    /* Recheck alternate branch under parent Task lock. Any discovered
     * native render-only intent blocks a new synthesis generation. */
    if (!handoff_bool(database,tx,render_retry,2,(const char *const[]){job_id,task_id},&yes,error)) goto done;
    if (yes) goto render_only;
    if (post_publish) {
        status=dubbing_retry_published(tx,task_id,publication,error);
        if (status!=200) goto done;
        status=500;
    }
    if (!post_publish && !handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (!post_publish && yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage,COALESCE(configuration->'manual_dub_operation_key'='null'::jsonb,false)"
        " AND COALESCE(configuration->'auto_dub_p2'='true'::jsonb,false)"
        " AND COALESCE(configuration->'dubbing'=jsonb_build_object('enabled',true,'provider',$2::text),false)"
        " AND COALESCE(configuration->'auto_publish'='false'::jsonb,false)"
        " AND COALESCE(configuration->'auto_publish_platforms'='[]'::jsonb,false)"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        2,(const char *const[]){task_id,provider},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        state=vr_db_result_value(row,0U,1U,NULL);
        const char *stage=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !stage) goto done;
        if (!strcmp(state,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(stage,"dubbing")) {
            value=vr_db_result_value(row,0U,3U,NULL);
            if (!value) goto done;
            if (strcmp(value,"t")) {
                status=409;vr_error_set(error,VR_ERROR_CONFLICT,
                    "same stage already running with different settings; cannot mutate an active generation");goto done;
            }
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,assets_sql,2,(const char *const[]){task_id,"video_raw"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"stage dubbing requires an existing V2 video_raw asset");goto done;
        }
        if (!handoff_bool(database,tx,assets_sql,2,(const char *const[]){task_id,"subtitle_srt"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"requested stage needs a translated SRT");goto done;
        }
        const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
        if (!vr_db_transaction_query(tx,insert_sql,4,(const char *const[]){task_id,provider,
            post_publish?publication:NULL,backend && !strcmp(backend,"index-echo")?"true":"false"},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);vr_db_result_free(row);row=NULL;
    }
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    status=dubbing_retry_receipt(database,workflow,response,error);
    goto done;
render_only:
    status=409;vr_error_set(error,VR_ERROR_CONFLICT,"P2 render-only retry requires original audio handoff verification");
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

/* Native namespace read rule from AssetRegistry::task_asset_key.
 * Unrecognized native prefixes may be registered historical reads, but a
 * recognized owner must match; legacy paths require owner + a leaf. */
static bool manual_dub_key(const char *key,size_t length,const char *task) {
    static const char *const native_dirs[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    static const char *const legacy_dirs[]={"raw","final","sub","work","log","meta","dub"};
    if (!vr_storage_key_valid(key,length)) return false;
    bool native=length>=3U && !memcmp(key,"v2/",3U);
    const char *prefix=native?key+3:key,*slash=strchr(prefix,'/');
    if (!slash) return native;
    size_t width=(size_t)(slash-prefix);
    const char *const *dirs=native?native_dirs:legacy_dirs;
    size_t count=native?sizeof(native_dirs)/sizeof(native_dirs[0]):sizeof(legacy_dirs)/sizeof(legacy_dirs[0]);
    bool found=false;
    for (size_t i=0;i<count;++i)
        if (strlen(dirs[i])==width && !memcmp(prefix,dirs[i],width)) {found=true;break;}
    if (!found) return native;
    const char *owner=slash+1,*tail=strchr(owner,'/');
    char id[37];size_t len=tail?(size_t)(tail-owner):strlen(owner);
    if (!vr_subtitle_uuid(owner,len,id)) return native;
    return !strcmp(id,task) && (native || tail!=NULL);
}

/* Manual native dubbing admission, including the original confirmed P1
 * exception. The operation key is a durable receipt, not permission to
 * mutate a newer stage. No append intent or external operation is created. */
int vr_manual_dubbing_admission(vr_db_pool *database,const vr_config *config,const char *task_id,
                                const char *body,size_t length,const atomic_bool *cancelled,
                                char **response,vr_error *error) {
    static const char *const keys[]={"subtitle_job_id","subtitle_video_key","operation_key","model_path","voice","preview_only"};
    static const char insert_sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','dubbing',CASE WHEN jsonb_typeof(config)='object' THEN"
        " CASE WHEN $7::uuid IS NOT NULL THEN jsonb_build_object('manual_dub_operation_key',$2::text,'manual_dub_request',"
        " jsonb_build_object('subtitle_job_id',$3::uuid,'source_video_key',$4::text,'model_path',$5::text),"
        " 'auto_dub_p2',true,'dubbing',jsonb_build_object('enabled',true),'auto_publish',false,'auto_publish_platforms','[]'::jsonb,"
        " 'post_publish_p2',$7::uuid,'post_publish_auto_append',false)"
        " ||CASE WHEN $8::boolean THEN '{\"parallel_echo\":true}'::jsonb ELSE '{}'::jsonb END ELSE"
        " (config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[])"
        " ||jsonb_build_object('manual_dub_operation_key',$2::text,'manual_dub_request',"
        " jsonb_build_object('subtitle_job_id',$3::uuid,'source_video_key',$4::text,'model_path',$5::text),"
        " 'auto_dub_p2',true,'dubbing',jsonb_build_object('enabled',true,'provider',$6::text),"
        " 'auto_publish',false,'auto_publish_platforms','[]'::jsonb) END ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'dubbing',generation,'vr2:'||id::text||':dubbing:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status=(CASE WHEN $7::uuid IS NOT NULL THEN 'published' ELSE 'rendered' END)::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage','dubbing')"
        " FROM workflow) SELECT id::text FROM workflow";
    static const char asset_sql[]="SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text=$2)";
    vr_json_document *doc=NULL;
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    char subtitle[37],workflow[37],publication[37]={0};
    const char *sub_id=NULL,*raw=NULL,*op=NULL,*model="youdub:voxcpm2",*voice="reference",*provider=NULL,*value=NULL;
    size_t sub_length=0U,raw_length=0U,op_length=0U,model_length=14U,voice_length=9U;
    bool preview=false,yes=false,create=true;
    int status=500;
    if (!database || !config || !task_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (cancelled && atomic_load(cancelled)) return 503;
    if (!body) body="";
    if (!dubbing_provider_depth_ok(body,length) ||
        !vr_json_parse(body,length,2U*1024U*1024U,&doc,error)) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native dubbing JSON");goto done;
    }
    if (!vr_json_root_is_object(doc) || !vr_json_object_has_only_keys(doc,keys,sizeof(keys)/sizeof(keys[0]))) goto shape;
    for (size_t i=0;i<sizeof(keys)/sizeof(keys[0]);++i) if (vr_json_object_key_count(doc,keys[i])>1U) goto shape;
    if (!vr_json_object_string(doc,"subtitle_job_id",&sub_id,&sub_length) ||
        !vr_subtitle_uuid(sub_id,sub_length,subtitle) ||
        !vr_json_object_string(doc,"subtitle_video_key",&raw,&raw_length) ||
        !vr_json_object_string(doc,"operation_key",&op,&op_length) ||
        (vr_json_object_has(doc,"model_path") && !vr_json_object_string(doc,"model_path",&model,&model_length)) ||
        (vr_json_object_has(doc,"voice") && !vr_json_object_string(doc,"voice",&voice,&voice_length)) ||
        (vr_json_object_has(doc,"preview_only") && !vr_json_object_bool(doc,"preview_only",&preview))) goto shape;
    if (!vr_db_query_params(database,"SELECT id,"
        " CASE WHEN created_at IS NULL OR updated_at IS NULL"
        " OR NOT isfinite(created_at) OR NOT isfinite(updated_at) THEN 'invalid'"
        " WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    const char *task_time=vr_db_result_value(row,0U,1U,NULL);
    if (!task_time || strcmp(task_time,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"manual dubbing task timestamps cannot decode as Chrono UTC");goto done;
    }
    vr_db_result_free(row);row=NULL;
    bool vox=model_length==14U && !memcmp(model,"youdub:voxcpm2",14U);
    bool moss=model_length==15U && !memcmp(model,"youdub:moss-tts",15U);
    bool echo_model=model_length==15U && !memcmp(model,"index-echo:s2st",15U);
    if ((!vox&&!moss&&!echo_model) || voice_length!=9U || memcmp(voice,"reference",9U) || preview) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"only configured full-video native dubbing without legacy previews is supported");goto done;
    }
    if (op_length>255U || !vr_subtitle_nonblank(op,op_length)) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"operation_key must be 1..255 bytes");goto done;
    }
    if (memchr(op,'\0',op_length) || memchr(raw,'\0',raw_length)) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid embedded NUL in dubbing request");goto done;
    }
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    bool echo=backend&&!strcmp(backend,"index-echo");
    if (!echo && (!config->youdub_python || !config->youdub_bridge)) {
        status=502;vr_error_set(error,VR_ERROR_UNAVAILABLE,"native dubbing backend is not configured");goto done;
    }
    if (echo_model && !echo) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"Index-Echo is not the selected backend");goto done;
    }
    if ((vox||moss) && echo) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"YouDub is not the selected backend");goto done;
    }
    const char *runtime=config->youdub_runtime;
    if (!runtime) runtime=getenv("VIDEOROLL_YOUDUB_RUNTIME");
    if (!runtime) runtime="/DATA/youdub-runtime";
    if (moss && !vr_dubbing_moss_installed(config,runtime)) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"MOSS-TTS-v1.5 or its Audio Tokenizer is not installed");goto done;
    }
    provider=moss?"moss-tts":"voxcpm2";
    if (!handoff_bool(database,NULL,
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.stage='subtitle' AND j.state='succeeded' AND w.task_id=$2::uuid)",
        2,(const char *const[]){subtitle,task_id},&yes,error)) goto done;
    if (!yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"completed V2 subtitle job does not belong to this task");goto done;
    }
    if (!handoff_bool(database,NULL,"SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind AND storage_key=$2)",
        2,(const char *const[]){task_id,raw},&yes,error)) goto done;
    if (!yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"YouDub source key must reference the task's V2 raw video");goto done;
    }
    if (!manual_dub_key(raw,raw_length,task_id)) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"storage key does not match task namespace");goto done;
    }
    /* Only legacy-layout input has physical read proof in original.
     * Native DB-owned input is verified by the later Worker, not read here. */
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    vr_subtitle_request original={0};
    memcpy(original.task_id,task_id,37U);original.raw_key=raw;
    if (!vr_db_transaction_begin(database,&tx,error)) goto done;
    if (!verify_original(tx,config->storage_root,&original,error)) {status=error_status(error);goto done;}
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    if (!handoff_bool(database,NULL,
        "SELECT COALESCE((SELECT storage_key=$2 FROM assets WHERE task_id=$1::uuid AND kind::text='video_raw'"
        " ORDER BY created_at DESC,id DESC LIMIT 1),false)",2,(const char *const[]){task_id,raw},&yes,error)) goto done;
    if (!yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"native YouDub requires the latest original video; source changed");goto done;
    }
    if (!handoff_bool(database,NULL,
        "SELECT COALESCE((SELECT id=$2::uuid FROM vr2_jobs WHERE task_id=$1::uuid AND stage='subtitle'"
        " AND state='succeeded' ORDER BY generation DESC,created_at DESC LIMIT 1),false)",
        2,(const char *const[]){task_id,subtitle},&yes,error)) goto done;
    if (!yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"native YouDub requires the latest completed subtitle job");goto done;
    }
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    char task_state[32];
    if (!value || strlen(value)>=sizeof(task_state)) goto done;
    memcpy(task_state,value,strlen(value)+1U);
    vr_db_result_free(row);row=NULL;
    /* Idempotent operation receipt precedes new-generation status and
     * publication fence, exactly as scheduler.restart_dubbing. */
    const char *params[]={task_id,op,subtitle,raw,model,provider};
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,configuration->'manual_dub_request'=jsonb_build_object("
        " 'subtitle_job_id',$3::uuid,'source_video_key',$4::text,'model_path',$5::text)"
        " FROM vr2_workflows WHERE task_id=$1::uuid AND configuration->>'manual_dub_operation_key'=$2"
        " ORDER BY generation ASC LIMIT 1",
        5,params,&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        value=vr_db_result_value(row,0U,1U,NULL);
        if (!value || strcmp(value,"t")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"YouDub operation key has been used for a different subtitle or raw video");goto done;
        }
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);create=false;
        vr_db_result_free(row);row=NULL;
        goto finish;
    }
    vr_db_result_free(row);row=NULL;
    const bool post_publish=!strcmp(task_state,"PUBLISHED");
    if (post_publish) {
        status=dubbing_retry_published(tx,task_id,publication,error);
        if (status!=200) goto done;
        status=500;
    }
    if (!strcmp(task_state,"CANCELED") || !strcmp(task_state,"PUBLISHING")) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"task status %s forbids stage restart",task_state);goto done;
    }
    if (!post_publish && !handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (!post_publish && yes) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage,COALESCE(configuration->'manual_dub_operation_key'=to_jsonb($2::text),false)"
        " AND COALESCE(configuration->'manual_dub_request'=jsonb_build_object("
        " 'subtitle_job_id',$3::uuid,'source_video_key',$4::text,'model_path',$5::text),false)"
        " AND COALESCE(configuration->'auto_dub_p2'='true'::jsonb,false)"
        " AND COALESCE(configuration->'dubbing'=jsonb_build_object('enabled',true,'provider',$6::text),false)"
        " AND COALESCE(configuration->'auto_publish'='false'::jsonb,false)"
        " AND COALESCE(configuration->'auto_publish_platforms'='[]'::jsonb,false)"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        6,params,&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        const char *state=vr_db_result_value(row,0U,1U,NULL),*stage=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !stage) goto done;
        if (!strcmp(state,"unknown")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(stage,"dubbing")) {
            value=vr_db_result_value(row,0U,3U,NULL);
            if (!value) goto done;
            if (strcmp(value,"t")) {
                status=409;vr_error_set(error,VR_ERROR_CONFLICT,
                    "same stage already running with different settings; cannot mutate an active generation");goto done;
            }
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,asset_sql,2,(const char *const[]){task_id,"video_raw"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"stage dubbing requires an existing V2 video_raw asset");goto done;
        }
        if (!handoff_bool(database,tx,asset_sql,2,(const char *const[]){task_id,"subtitle_srt"},&yes,error)) goto done;
        if (!yes) {
            status=409;vr_error_set(error,VR_ERROR_CONFLICT,"requested stage needs a translated SRT");goto done;
        }
        if (!vr_db_transaction_query(tx,insert_sql,8,(const char *const[]){task_id,op,subtitle,raw,model,provider,
            post_publish?publication:NULL,echo?"true":"false"},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);vr_db_result_free(row);row=NULL;
    }
finish:
    if (cancelled && atomic_load(cancelled)) {status=503;goto done;}
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    status=dubbing_retry_receipt(database,workflow,response,error);
    goto done;
shape:
    status=422;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native dubbing request fields");
done:
    vr_db_result_free(row);vr_json_document_free(doc);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

int vr_subtitle_manual_action(vr_db_pool *database, const char *root,
                              const char *task_id, const char *body,
                              size_t length, char **response, vr_error *error) {
    /* The original typed extractor runs first; read_task then decodes the
     * V1-visible task before subtitle_config's business validation. */
    static const char visibility_sql[] =
        "SELECT CASE WHEN t.created_at IS NULL OR t.updated_at IS NULL"
        " OR NOT isfinite(t.created_at) OR NOT isfinite(t.updated_at) THEN 'invalid'"
        " WHEN extract(year FROM t.created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM t.updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM tasks t WHERE t.id=$1::uuid"
        " AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v WHERE v.task_id=t.id))";
    static const char request_sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'runtime_profile',false,"
        "'input',jsonb_build_object('type','storage','key','v2/raw/'||$1::text||'/manual-action.mp4'))::text";
    static const char overrides_sql[] =
        "SELECT jsonb_build_object('subtitle',jsonb_strip_nulls(jsonb_build_object("
        "'resume',CASE WHEN $1::jsonb->'resume'='true'::jsonb THEN true END,"
        "'asr_engine',$1::jsonb->'asr_engine','asr_language',$1::jsonb->'asr_language',"
        "'asr_model',$1::jsonb->'asr_model','translate_enabled',$1::jsonb->'translate_enabled',"
        "'translate_provider',$1::jsonb->'translate_provider',"
        "'translate_model_provider_id',$1::jsonb->'translate_model_provider_id',"
        "'translate_model_id',$1::jsonb->'translate_model_id','target_lang',$1::jsonb->'target_lang',"
        "'translate_style',$1::jsonb->'translate_style','bilingual',$1::jsonb->'bilingual',"
        "'formats',$1::jsonb->'formats','translate_batch_size',$1::jsonb->'translate_batch_size',"
        "'translate_parallelism',$1::jsonb->'translate_parallelism',"
        "'translate_enable_summary',$1::jsonb->'translate_enable_summary',"
        "'translate_glossary',$1::jsonb->'translate_glossary',"
        "'prefer_youtube_subtitles',CASE WHEN $3::boolean THEN ($2::text<>'off') END,"
        "'youtube_subtitle_mode',CASE WHEN $3::boolean THEN $2::text END)),"
        "'render',jsonb_strip_nulls(jsonb_build_object('burn_in',$1::jsonb->'burn_in',"
        "'soft_sub',$1::jsonb->'soft_sub','ass_style',$1::jsonb->'ass_style',"
        "'video_codec',$1::jsonb->'video_codec','use_intel_gpu',$1::jsonb->'use_intel_gpu',"
        "'video_crf',$1::jsonb->'video_crf','video_preset',$1::jsonb->'video_preset',"
        "'primary_font_scale_percent',$1::jsonb->'primary_font_scale_percent',"
        "'secondary_font_scale_percent',$1::jsonb->'secondary_font_scale_percent')),"
        "'auto_publish',false,'auto_publish_platforms','[]'::jsonb)::text";
    vr_json_document *document = NULL;
    vr_db_result *row = NULL;
    char mode[16];
    bool has_mode = false;
    char *body_json = NULL, *request_body = NULL, *overrides = NULL;
    int status = 500;
    *response = NULL;
    if (!vr_json_parse(body, length, 2U * 1024U * 1024U, &document, error)) return 400;
    if (!validate_manual_action_shape(document, error)) {
        status = 400;
        goto done;
    }
    if (!vr_db_query_params(database, visibility_sql, 1, (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        status = 404;
        goto done;
    }
    const char *time_guard = vr_db_result_value(row, 0U, 0U, NULL);
    if (time_guard == NULL || strcmp(time_guard, "ok") != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "manual subtitle task timestamps cannot decode as Chrono UTC");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!validate_manual_action(document, error, mode, &has_mode)) {
        status = 400;
        goto done;
    }
    size_t body_length = 0U;
    if (!vr_json_value_write(document, vr_json_root_value(document),
                             2U * 1024U * 1024U, &body_json, &body_length, error)) {
        status = 400;
        goto done;
    }
    (void)body_length;
    if (!vr_db_query_params(database, overrides_sql, 3,
            (const char *const[]){body_json, has_mode ? mode : NULL, has_mode ? "true" : "false"},
            &row, error)) goto done;
    size_t overrides_length;
    const char *serialized_overrides = vr_db_result_value(row, 0U, 0U, &overrides_length);
    if (serialized_overrides == NULL ||
        (overrides = malloc(overrides_length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize subtitle action settings");
        goto done;
    }
    memcpy(overrides, serialized_overrides, overrides_length + 1U);
    vr_db_result_free(row);
    row = NULL;
    /* restart_at checks the override budget before acquiring the task lock. */
    if (!check_subtitle_overrides_limit(overrides, error)) {
        status = error_status(error);
        goto done;
    }
    if (!vr_db_query_params(database, request_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    size_t request_length;
    const char *serialized_request = vr_db_result_value(row, 0U, 0U, &request_length);
    if (serialized_request == NULL || (request_body = malloc(request_length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize subtitle action request");
        goto done;
    }
    memcpy(request_body, serialized_request, request_length + 1U);
    status = subtitle_job_create(database, root, request_body, request_length, 2,
                                 overrides, NULL, response, error);
done:
    vr_db_result_free(row);
    vr_json_document_free(document);
    free(body_json);
    free(request_body);
    free(overrides);
    return status;
}

int vr_subtitle_resume_action(vr_db_pool *database, const char *root,
                              const char *task_id, char **response, vr_error *error) {
    /* task_manual::resume_subtitle is a bodyless scheduler admission,
     * not a synthetic standalone subtitle job request. Read visibility
     * and historical checkpoint first, then acquire the scheduler locks. */
    static const char visible_sql[] =
        "SELECT CASE WHEN t.created_at IS NULL OR t.updated_at IS NULL"
        " OR NOT isfinite(t.created_at) OR NOT isfinite(t.updated_at)"
        " OR extract(year FROM t.created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM t.updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM tasks t WHERE t.id=$1::uuid"
        " AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v WHERE v.task_id=t.id))";
    static const char raw_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char overrides_sql[] =
        "SELECT (jsonb_build_object('auto_publish',false,'auto_publish_platforms','[]'::jsonb)"
        " || CASE WHEN $1::jsonb IS NOT NULL THEN jsonb_build_object('subtitle_resume_plan',$1::jsonb,"
        " 'auto_dub_p2',false,'standalone_subtitle_runtime_profile',false) ELSE '{}'::jsonb END)::text";
    static const char insert_sql[] =
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','subtitle',"
        " CASE WHEN jsonb_typeof(config)='object' THEN (config-"
        " (ARRAY['source_recovery','manual_download_only','manual_download_enqueued','after_render_publish',"
        " 'after_render_input','subtitle_resume_plan','p1_first','parallel_echo','parallel_youdub',"
        " 'post_publish_p2','post_publish_auto_append']::text[]"
        " || CASE WHEN $2::jsonb ? 'standalone_subtitle_runtime_profile' THEN"
        " ARRAY['legacy_auto_runtime_profile','subtitle','render','selective_retranslate',"
        " 'auto_publish','auto_publish_platforms','auto_dub_p2','dubbing','publish',"
        " 'auto_publish_dubbing_job_id']::text[] ELSE ARRAY[]::text[] END))||$2::jsonb"
        " ELSE config END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'subtitle',generation,'vr2:'||id::text||':subtitle:'||generation::text,"
        " '{}'::jsonb,5,'rust-v2' FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status='downloaded',error_code=NULL,error_message=NULL,updated_at=now()"
        " WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        " jsonb_build_object('generation',generation,'stage','subtitle') FROM workflow) SELECT id::text FROM workflow";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL,*config=NULL;
    vr_subtitle_request request={0};
    char *plan=NULL,*compact=NULL;
    vr_json_document *document=NULL;
    char workflow[37];
    const char *value,*overrides;
    size_t compact_length=0U;
    bool yes=false,create=true;
    int status=500;
    if (!database || !root || !task_id || !response || !error) return 500;
    *response=NULL;vr_error_clear(error);
    if (!vr_db_query_params(database,visible_sql,1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value || strcmp(value,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"resume task timestamps cannot decode as Chrono UTC");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,raw_sql,1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        request.raw_key=vr_db_result_value(row,0U,0U,NULL);
        if (!request.raw_key || !vr_subtitle_uuid(task_id,strlen(task_id),request.task_id)) {
            vr_error_set(error,VR_ERROR_INTERNAL,"invalid persisted resume identity");goto done;
        }
        request.resume=true;
        /* The checkpoint read is separate from restart locks, as in Rust. */
        if (!vr_db_transaction_begin(database,&tx,error) ||
            !vr_subtitle_resume_prepare(tx,root,&request,&plan,error)) goto done;
        if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
        tx=NULL;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,overrides_sql,1,(const char *const[]){plan},&config,error)) goto done;
    overrides=vr_db_result_value(config,0U,0U,NULL);
    if (!overrides) goto done;
    if (!vr_json_parse(overrides,strlen(overrides),4U*1024U*1024U,&document,error) ||
        !vr_json_write(document,&compact,&compact_length,error)) goto done;
    if (compact_length>VR_SUBTITLE_OVERRIDES_LIMIT) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"workflow overrides exceed 64KB");goto done;
    }
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-owned task not found");goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value) goto done;
    if (!strcmp(value,"PUBLISHED") || !strcmp(value,"CANCELED") || !strcmp(value,"PUBLISHING")) {
        vr_error_set(error,VR_ERROR_CONFLICT,"task status %s forbids stage restart",value);goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!handoff_bool(database,tx,stage_restart_publish_fence,1,(const char *const[]){task_id},&yes,error)) goto done;
    if (yes) {
        vr_error_set(error,VR_ERROR_CONFLICT,"a queued, successful or uncertain publication blocks restart; verify external outcome first");goto done;
    }
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,state,current_stage,NOT EXISTS(SELECT 1 FROM jsonb_each($2::jsonb) c(k,v)"
        " WHERE (w.configuration->c.k) IS DISTINCT FROM c.v) FROM vr2_workflows w WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE OF w",
        2,(const char *const[]){task_id,overrides},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        const char *state=vr_db_result_value(row,0U,1U,NULL);
        const char *current=vr_db_result_value(row,0U,2U,NULL);
        if (!state || !current) goto done;
        if (!strcmp(state,"unknown")) {
            vr_error_set(error,VR_ERROR_CONFLICT,"uncertain external workflow must be reconciled first");goto done;
        }
        if (!strcmp(state,"running") && !strcmp(current,"subtitle")) {
            const char *matches=vr_db_result_value(row,0U,3U,NULL);
            if (!matches || strcmp(matches,"t")) {
                vr_error_set(error,VR_ERROR_CONFLICT,"same stage already running with different settings; cannot mutate an active generation");goto done;
            }
            value=vr_db_result_value(row,0U,0U,NULL);
            if (!value || strlen(value)!=36U) goto done;
            memcpy(workflow,value,37U);create=false;
        } else if (!strcmp(state,"running") || !strcmp(state,"paused")) {
            vr_error_set(error,VR_ERROR_CONFLICT,"another workflow is active or paused; stop or resume it before restarting");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (create) {
        if (!handoff_bool(database,tx,
            "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)",
            1,(const char *const[]){task_id},&yes,error)) goto done;
        if (!yes) {
            vr_error_set(error,VR_ERROR_CONFLICT,"stage subtitle requires an existing V2 video_raw asset");goto done;
        }
        if (!vr_db_transaction_query(tx,insert_sql,2,(const char *const[]){task_id,overrides},&row,error)) goto done;
        value=vr_db_result_value(row,0U,0U,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    /* Rust scheduler::workflow decodes the row after commit, then
     * task_manual::response reads the actual job (including any state). */
    if (!vr_db_query_params(database,
        "SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at)"
        " OR NOT isfinite(updated_at) OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid' ELSE 'ok' END"
        " FROM vr2_workflows WHERE id=$1::uuid",1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow %s",workflow);goto done;
    }
    value=vr_db_result_value(row,0U,0U,NULL);
    if (!value || strcmp(value,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"resume workflow timestamps cannot decode as Chrono UTC");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!vr_db_query_params(database,
        "SELECT jsonb_build_object('job_id',id,'status',state)::text FROM vr2_jobs"
        " WHERE workflow_id=$1::uuid AND stage='subtitle' ORDER BY created_at DESC LIMIT 1",
        1,(const char *const[]){workflow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"new V2 workflow has no stage job");goto done;
    }
    if (reply(row,0U,response,error)) status=200;
done:
    vr_db_result_free(row);vr_db_result_free(config);
    if (tx) vr_db_transaction_rollback(tx);
    vr_json_document_free(document);free(compact);free(plan);
    if (status!=200) {
        free(*response);*response=NULL;status=error_status(error);
    }
    return status;
}

int vr_subtitle_resume_recent(vr_db_pool *database, const char *root,
                              const char *task_id, const char *updated_at,
                              const char *old_job_id,
                              const char *old_request_json,
                              const char *raw_key, char job_id[37],
                              vr_error *error) {
    static const char original_request_sql[] =
        "SELECT (($2::jsonb-'after_render') || jsonb_build_object("
        " 'task_id',$1::uuid,"
        " 'runtime_profile',CASE WHEN jsonb_typeof($2::jsonb->'runtime_profile')='boolean'"
        "   THEN $2::jsonb->'runtime_profile' ELSE 'false'::jsonb END,"
        " 'resume',true))::text";
    static const char generated_request_sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'runtime_profile',true,"
        " 'input',jsonb_build_object('type','storage','key',$2::text))::text";
    vr_db_result *result = NULL;
    vr_subtitle_bulk_resume_guard guard = {
        .updated_at = updated_at,
        .old_job_id = old_job_id,
        .old_request_json = old_request_json,
        .raw_key = raw_key
    };
    vr_json_document *document = NULL;
    char *request_body = NULL;
    char *response = NULL;
    size_t request_length = 0U;
    int status = 500;
    if (database == NULL || root == NULL || task_id == NULL ||
        updated_at == NULL || raw_key == NULL || job_id == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid recent subtitle resume request");
        return 400;
    }
    job_id[0] = '\0';
    vr_error_clear(error);
    const char *statement = old_request_json != NULL
        ? original_request_sql : generated_request_sql;
    if (!vr_db_query_params(database, statement, 2,
            (const char *const[]){task_id,
                                  old_request_json != NULL ? old_request_json : raw_key},
            &result, error)) goto done;
    const char *serialized = vr_db_result_value(result, 0U, 0U, &request_length);
    if (serialized == NULL || (request_body = malloc(request_length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to serialize recent subtitle resume request");
        goto done;
    }
    memcpy(request_body, serialized, request_length + 1U);
    vr_db_result_free(result);
    result = NULL;
    status = subtitle_job_create(database, root, request_body, request_length,
                                 4, NULL, &guard, &response, error);
    if (status != 200) goto done;
    if (!vr_json_parse(response, strlen(response), 4096U, &document, error) ||
        !vr_json_root_is_object(document) ||
        !vr_json_object_string(document, "job_id", &serialized, &request_length) ||
        request_length != 36U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "recent subtitle resume returned an invalid job receipt");
        status = 500;
        goto done;
    }
    memcpy(job_id, serialized, 36U);
    job_id[36] = '\0';
    vr_error_clear(error);
done:
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(request_body);
    free(response);
    return status;
}

/* chrono emits UTC with no fraction for whole seconds, otherwise 3 or 6 digits. */
#define UTC_TIMESTAMP(column) \
    " to_char(" column " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " column ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " column ")::bigint%1000=0 THEN" \
    " to_char(" column ",'.MS\"Z\"') ELSE to_char(" column ",'.US\"Z\"') END"

int vr_subtitle_job_get(vr_db_pool *database, const char *job_id,
                        char **response, vr_error *error) {
    static const char sql[] =
        "WITH legacy AS (SELECT id,task_id,status::text,progress,logs_key,error_message,created_at,updated_at"
        " FROM subtitle_jobs WHERE id=$1::uuid), picked AS (SELECT * FROM legacy UNION ALL"
        " SELECT id,task_id,CASE WHEN state IN ('pending','awaiting') THEN 'queued'"
        " WHEN state IN ('succeeded','running','failed','canceled') THEN state ELSE 'paused' END,"
        " CASE WHEN state='succeeded' THEN 100 ELSE 0 END,NULL,last_error,created_at,updated_at"
        " FROM vr2_jobs WHERE id=$1::uuid AND stage='subtitle' AND NOT EXISTS(SELECT 1 FROM legacy))"
        " SELECT jsonb_build_object('job_id',p.id,'task_id',p.task_id,'status',p.status,'progress',p.progress,"
        " 'logs_key',p.logs_key,'error_message',p.error_message,'created_at'," UTC_TIMESTAMP("p.created_at")
        ",'updated_at'," UTC_TIMESTAMP("p.updated_at") ","
        " 'artifacts',COALESCE((SELECT jsonb_agg(jsonb_build_object('kind',a.kind::text,'key',a.storage_key)"
        " ORDER BY a.created_at) FROM assets a WHERE a.task_id=p.task_id AND a.kind::text IN"
        " ('audio_wav','segments_json','subtitle_srt','subtitle_ass','video_final','log')),'[]'::jsonb))::text FROM picked p";
    vr_db_result *row = NULL;
    char id[37];
    unsigned char parsed[16];
    static const char hex[] = "0123456789abcdef";
    *response = NULL;
    /* Rust Path<Uuid> accepts a case-insensitive URN prefix. Keep this
     * read-side parser local: mutation request UUID validation is unchanged. */
    if (!vr_agent_uuid_parse(job_id, strlen(job_id), parsed)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job UUID");
        return 400;
    }
    size_t pos = 0U;
    for (size_t i = 0U; i < sizeof(parsed); ++i) {
        if (i == 4U || i == 6U || i == 8U || i == 10U) id[pos++] = '-';
        id[pos++] = hex[parsed[i] >> 4U];
        id[pos++] = hex[parsed[i] & 15U];
    }
    id[pos] = '\0';
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){id}, &row, error)) return 500;
    int code = 500;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "subtitle job not found");
        code = 404;
    } else if (reply(row, 0U, response, error)) code = 200;
    vr_db_result_free(row);
    return code;
}
