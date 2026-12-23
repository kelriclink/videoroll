#define _POSIX_C_SOURCE 200809L

#include "videoroll/settings_review.h"

#include "videoroll/json.h"

#include <unicode/ustring.h>
#include <unicode/utypes.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define VR_REVIEW_MAX_WORDS 300U
#define VR_REVIEW_MAX_WORD_CHARS 80U
#define VR_REVIEW_MAX_RULE_CHARS 4000U
#define VR_REVIEW_JSON_LIMIT (4U * 1024U * 1024U)

typedef struct {
    char *text;
    size_t text_length;
    char *lowercase;
    size_t lowercase_length;
} vr_review_word;

typedef struct {
    vr_review_word items[VR_REVIEW_MAX_WORDS];
    size_t count;
} vr_review_words;

typedef struct {
    bool enabled;
    vr_review_words blocked_words;
    char *ai_rules;
    size_t ai_rules_length;
} vr_review_settings;

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width, uint32_t *codepoint) {
    size_t needed;
    uint32_t value;
    size_t index;
    unsigned char first;

    if (remaining == 0U) return false;
    first = text[0];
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

static bool text_bounds(const char *text, size_t text_length,
                        size_t *start, size_t *end, size_t *characters) {
    size_t cursor = 0U;
    size_t span = 0U;
    size_t last_character_count = 0U;
    bool started = false;

    *start = 0U;
    *end = 0U;
    *characters = 0U;
    while (cursor < text_length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor,
                         text_length - cursor, &width, &codepoint)) {
            return false;
        }
        if (!unicode_whitespace(codepoint)) {
            if (!started) {
                *start = cursor;
                started = true;
                span = 0U;
            }
            *end = cursor + width;
        }
        if (started) {
            ++span;
            if (!unicode_whitespace(codepoint)) last_character_count = span;
        }
        cursor += width;
    }
    if (started) *characters = last_character_count;
    return true;
}

static bool utf8_prefix_length(const char *text, size_t text_length,
                               size_t max_characters, size_t *prefix_length) {
    size_t cursor = 0U;
    size_t characters = 0U;
    while (cursor < text_length && characters < max_characters) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor,
                         text_length - cursor, &width, &codepoint)) {
            return false;
        }
        cursor += width;
        ++characters;
    }
    *prefix_length = cursor;
    return true;
}

static bool lowercase_utf8(const char *text, size_t text_length,
                           char **lowercase, size_t *lowercase_length,
                           vr_error *error) {
    UErrorCode status = U_ZERO_ERROR;
    int32_t source_length = 0;
    int32_t lowered_length;
    int32_t utf8_length = 0;
    int32_t written_length = 0;
    UChar *source = NULL;
    UChar *lowered = NULL;
    char *output = NULL;

    *lowercase = NULL;
    *lowercase_length = 0U;
    if (text_length > (size_t)INT32_MAX) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked word is too long");
        return false;
    }
    (void)u_strFromUTF8(NULL, 0, &source_length, text, (int32_t)text_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked word is not valid UTF-8");
        return false;
    }
    if ((size_t)source_length > (SIZE_MAX / sizeof(UChar)) - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "blocked word is too large");
        return false;
    }
    source = malloc(((size_t)source_length + 1U) * sizeof(UChar));
    if (source == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize blocked word");
        return false;
    }
    status = U_ZERO_ERROR;
    u_strFromUTF8(source, source_length + 1, &source_length,
                  text, (int32_t)text_length, &status);
    if (U_FAILURE(status)) goto icu_error;

    status = U_ZERO_ERROR;
    lowered_length = u_strToLower(NULL, 0, source, source_length, "", &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto icu_error;
    if ((size_t)lowered_length > (SIZE_MAX / sizeof(UChar)) - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "lowercase blocked word is too large");
        goto failure;
    }
    lowered = malloc(((size_t)lowered_length + 1U) * sizeof(UChar));
    if (lowered == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize blocked word");
        goto failure;
    }
    status = U_ZERO_ERROR;
    lowered_length = u_strToLower(lowered, lowered_length + 1,
                                  source, source_length, "", &status);
    if (U_FAILURE(status)) goto icu_error;

    status = U_ZERO_ERROR;
    (void)u_strToUTF8(NULL, 0, &utf8_length, lowered, lowered_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto icu_error;
    output = malloc((size_t)utf8_length + 1U);
    if (output == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize blocked word");
        goto failure;
    }
    status = U_ZERO_ERROR;
    u_strToUTF8(output, utf8_length + 1, &written_length,
                lowered, lowered_length, &status);
    if (U_FAILURE(status) || written_length != utf8_length) goto icu_error;
    *lowercase = output;
    *lowercase_length = (size_t)written_length;
    free(source);
    free(lowered);
    return true;

icu_error:
    vr_error_set(error, VR_ERROR_INTERNAL, "Unicode lowercase conversion failed");
failure:
    free(output);
    free(source);
    free(lowered);
    return false;
}

static void words_clear(vr_review_words *words) {
    size_t index;
    for (index = 0U; index < words->count; ++index) {
        free(words->items[index].text);
        free(words->items[index].lowercase);
    }
    memset(words, 0, sizeof(*words));
}

static bool words_add(vr_review_words *words, const char *text,
                      size_t text_length, vr_error *error) {
    size_t start = 0U;
    size_t end = 0U;
    size_t characters = 0U;
    size_t word_length;
    size_t index;
    char *word;
    char *lowercase = NULL;
    size_t lowercase_length = 0U;

    if (!text_bounds(text, text_length, &start, &end, &characters)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked word is not valid UTF-8");
        return false;
    }
    if (characters == 0U) return true;
    word_length = end - start;
    if (characters > VR_REVIEW_MAX_WORD_CHARS &&
        !utf8_prefix_length(text + start, word_length,
                            VR_REVIEW_MAX_WORD_CHARS, &word_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked word is not valid UTF-8");
        return false;
    }
    word = malloc(word_length + 1U);
    if (word == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize blocked word");
        return false;
    }
    memcpy(word, text + start, word_length);
    word[word_length] = '\0';
    if (!lowercase_utf8(word, word_length, &lowercase,
                        &lowercase_length, error)) {
        free(word);
        return false;
    }
    for (index = 0U; index < words->count; ++index) {
        if (words->items[index].lowercase_length == lowercase_length &&
            memcmp(words->items[index].lowercase, lowercase, lowercase_length) == 0) {
            free(word);
            free(lowercase);
            return true;
        }
    }
    if (words->count >= VR_REVIEW_MAX_WORDS) {
        free(word);
        free(lowercase);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "too many blocked words");
        return false;
    }
    words->items[words->count].text = word;
    words->items[words->count].text_length = word_length;
    words->items[words->count].lowercase = lowercase;
    words->items[words->count].lowercase_length = lowercase_length;
    ++words->count;
    return true;
}

static bool is_word_separator(uint32_t codepoint) {
    return codepoint == 0x0AU || codepoint == 0x2CU || codepoint == 0xFF0CU ||
           codepoint == 0x3BU || codepoint == 0xFF1BU;
}

static bool normalize_word_string(vr_review_words *words, const char *text,
                                  size_t text_length, vr_error *error) {
    size_t cursor = 0U;
    size_t segment_start = 0U;
    size_t segments = 0U;
    while (cursor < text_length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor,
                         text_length - cursor, &width, &codepoint)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked words must be valid UTF-8");
            return false;
        }
        if (is_word_separator(codepoint)) {
            ++segments;
            if (segments > VR_REVIEW_MAX_WORDS) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "too many blocked words");
                return false;
            }
            if (!words_add(words, text + segment_start, cursor - segment_start, error)) {
                return false;
            }
            segment_start = cursor + width;
        }
        cursor += width;
    }
    ++segments;
    if (segments > VR_REVIEW_MAX_WORDS) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "too many blocked words");
        return false;
    }
    return words_add(words, text + segment_start,
                     text_length - segment_start, error);
}

static bool normalize_word_array(vr_review_words *words,
                                 const vr_json_document *document,
                                 const char *key, vr_error *error) {
    size_t count = 0U;
    size_t index;
    if (!vr_json_object_array_size(document, key, &count)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "blocked_words must be string or string array");
        return false;
    }
    if (count > VR_REVIEW_MAX_WORDS) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "too many blocked words");
        return false;
    }
    for (index = 0U; index < count; ++index) {
        const char *item = NULL;
        size_t item_length = 0U;
        if (!vr_json_object_array_string(document, key, index,
                                         &item, &item_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "blocked word must be string");
            return false;
        }
        if (!words_add(words, item, item_length, error)) return false;
    }
    return true;
}

static bool normalize_words_value(vr_review_words *words,
                                  const vr_json_document *document,
                                  const char *key, vr_error *error) {
    const char *text = NULL;
    size_t text_length = 0U;
    size_t array_count = 0U;
    if (vr_json_object_is_null(document, key)) return true;
    if (vr_json_object_string(document, key, &text, &text_length)) {
        return normalize_word_string(words, text, text_length, error);
    }
    if (vr_json_object_array_size(document, key, &array_count)) {
        return normalize_word_array(words, document, key, error);
    }
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                 "blocked_words must be string or string array");
    return false;
}

static bool normalize_rules_value(const vr_json_document *document,
                                  const char *key, char **rules,
                                  size_t *rules_length, vr_error *error) {
    const char *raw = NULL;
    size_t raw_length = 0U;
    size_t start = 0U;
    size_t end = 0U;
    size_t characters = 0U;
    char *copy;

    *rules = NULL;
    *rules_length = 0U;
    if (!vr_json_object_string(document, key, &raw, &raw_length)) {
        copy = malloc(1U);
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize review rules");
            return false;
        }
        copy[0] = '\0';
        *rules = copy;
        return true;
    }
    if (!text_bounds(raw, raw_length, &start, &end, &characters)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "review rules must be valid UTF-8");
        return false;
    }
    if (characters > VR_REVIEW_MAX_RULE_CHARS) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "review rules exceed 4000 characters");
        return false;
    }
    copy = malloc(end - start + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize review rules");
        return false;
    }
    memcpy(copy, raw + start, end - start);
    copy[end - start] = '\0';
    *rules = copy;
    *rules_length = end - start;
    return true;
}

static bool build_settings_json(const vr_review_settings *settings,
                                char **json, size_t *json_length,
                                vr_error *error) {
    static const char empty_object[] = "{}";
    const char *values[VR_REVIEW_MAX_WORDS];
    size_t lengths[VR_REVIEW_MAX_WORDS];
    vr_json_document *document = NULL;
    size_t index;
    bool succeeded = false;

    if (!vr_json_parse(empty_object, sizeof(empty_object) - 1U,
                       sizeof(empty_object) - 1U, &document, error)) {
        return false;
    }
    for (index = 0U; index < settings->blocked_words.count; ++index) {
        values[index] = settings->blocked_words.items[index].text;
        lengths[index] = settings->blocked_words.items[index].text_length;
    }
    if (!vr_json_object_set_bool(document, "enabled", settings->enabled, error) ||
        !vr_json_object_set_string_array(document, "blocked_words", values,
                                         lengths, settings->blocked_words.count, error) ||
        !vr_json_object_set_string(document, "ai_rules", settings->ai_rules,
                                   settings->ai_rules_length, error) ||
        !vr_json_write(document, json, json_length, error)) {
        goto done;
    }
    succeeded = true;
done:
    vr_json_document_free(document);
    return succeeded;
}

static void settings_clear(vr_review_settings *settings) {
    words_clear(&settings->blocked_words);
    free(settings->ai_rules);
    memset(settings, 0, sizeof(*settings));
}

static bool apply_existing_settings(vr_review_settings *settings,
                                    const vr_json_document *document,
                                    vr_error *error) {
    bool enabled;
    if (!vr_json_root_is_object(document)) return true;
    if (vr_json_object_bool(document, "enabled", &enabled)) {
        settings->enabled = enabled;
    }
    if (vr_json_object_has(document, "blocked_words") &&
        !normalize_words_value(&settings->blocked_words, document,
                               "blocked_words", error)) {
        return false;
    }
    if (vr_json_object_has(document, "ai_rules")) {
        char *rules = NULL;
        size_t rules_length = 0U;
        if (!normalize_rules_value(document, "ai_rules", &rules,
                                   &rules_length, error)) return false;
        free(settings->ai_rules);
        settings->ai_rules = rules;
        settings->ai_rules_length = rules_length;
    }
    return true;
}

static bool settings_init(vr_review_settings *settings, vr_error *error) {
    memset(settings, 0, sizeof(*settings));
    settings->enabled = true;
    settings->ai_rules = malloc(1U);
    if (settings->ai_rules == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate review settings");
        return false;
    }
    settings->ai_rules[0] = '\0';
    return true;
}

static bool read_setting_document(vr_db_pool *database,
                                  vr_db_transaction *transaction,
                                  bool in_transaction,
                                  vr_json_document **document,
                                  vr_error *error) {
    static const char query[] =
        "SELECT value_json::text FROM app_settings WHERE key=$1";
    static const char key[] = "publish.review.settings";
    const char *parameters[1] = {key};
    vr_db_result *result = NULL;
    const char *raw;
    size_t raw_length = 0U;
    bool queried = in_transaction
        ? vr_db_transaction_query(transaction, query, 1, parameters, &result, error)
        : vr_db_query_params(database, query, 1, parameters, &result, error);

    if (!queried) return false;
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        return vr_json_parse("{}", 2U, 2U, document, error);
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "review settings query returned an invalid row");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &raw_length);
    if (raw == NULL || raw_length > VR_REVIEW_JSON_LIMIT ||
        !vr_json_parse(raw, raw_length, VR_REVIEW_JSON_LIMIT, document, error)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "review settings JSON is unreadable");
        return false;
    }
    vr_db_result_free(result);
    return true;
}

static bool normalize_current_settings(vr_db_pool *database,
                                       vr_db_transaction *transaction,
                                       bool in_transaction,
                                       bool reject_unknown_keys,
                                       vr_review_settings *settings,
                                       vr_error *error) {
    static const char *const allowed_keys[] = {"enabled", "blocked_words", "ai_rules"};
    vr_json_document *current = NULL;
    bool succeeded;
    if (!read_setting_document(database, transaction, in_transaction,
                               &current, error)) return false;
    if (reject_unknown_keys && vr_json_root_is_object(current) &&
        !vr_json_object_has_only_keys(current, allowed_keys,
                                      sizeof(allowed_keys) / sizeof(allowed_keys[0]))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported review setting key");
        vr_json_document_free(current);
        return false;
    }
    succeeded = apply_existing_settings(settings, current, error);
    vr_json_document_free(current);
    return succeeded;
}

static bool copy_public_json(const char *json, size_t json_length,
                             char **output, size_t *output_length,
                             vr_error *error) {
    char *copy = malloc(json_length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy review settings response");
        return false;
    }
    memcpy(copy, json, json_length);
    copy[json_length] = '\0';
    *output = copy;
    *output_length = json_length;
    return true;
}

bool vr_settings_review_json(vr_db_pool *database,
                             char **json,
                             size_t *json_length,
                             vr_error *error) {
    vr_review_settings settings;
    char *normalized = NULL;
    size_t normalized_length = 0U;
    bool initialized = false;
    bool succeeded = false;

    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid review settings query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);
    if (!settings_init(&settings, error)) goto done;
    initialized = true;
    if (!normalize_current_settings(database, NULL, false, false, &settings, error) ||
        !build_settings_json(&settings, &normalized, &normalized_length, error) ||
        !copy_public_json(normalized, normalized_length, json, json_length, error)) {
        goto done;
    }
    succeeded = true;
done:
    if (initialized) settings_clear(&settings);
    free(normalized);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

bool vr_settings_review_json_tx(vr_db_transaction *transaction, char **json,
                                size_t *length, vr_error *error) {
    vr_review_settings settings;
    *json=NULL;*length=0;
    if(!transaction || !settings_init(&settings,error))return false;
    bool ok=normalize_current_settings(NULL,transaction,true,false,&settings,error)
        && build_settings_json(&settings,json,length,error);
    settings_clear(&settings);
    if(!ok){free(*json);*json=NULL;*length=0;}
    return ok;
}

bool vr_settings_review_update_json(vr_db_pool *database,
                                    const char *body,
                                    size_t body_length,
                                    char **json,
                                    size_t *json_length,
                                    vr_error *error) {
    static const char lock_query[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('vr2.publish.review.settings',0))";
    static const char persist_query[] =
        "INSERT INTO app_settings(key,value_json,version) VALUES($1,$2::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=$2::jsonb,"
        " version=app_settings.version+1,updated_at=now()";
    static const char invalidate_query[] =
        "UPDATE tasks SET publish_review_fingerprint=NULL,publish_review_approved=NULL,"
        " publish_review_result=NULL,publish_review_checked_at=NULL"
        " WHERE publish_review_fingerprint IS NOT NULL";
    static const char *const allowed_keys[] = {"enabled", "blocked_words", "ai_rules"};
    vr_json_document *input = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_review_settings settings;
    char *normalized_json = NULL;
    size_t normalized_json_length = 0U;
    const char *parameters[2];
    bool settings_initialized = false;
    bool transaction_active = false;
    bool succeeded = false;
    bool enabled;

    if (database == NULL || json == NULL || json_length == NULL ||
        (body == NULL && body_length != 0U)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid review settings update");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);
    if (!vr_json_parse(body, body_length, 1024U * 1024U, &input, error)) goto done;
    if (!vr_json_root_is_object(input)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "review settings must be object");
        goto done;
    }
    if (!vr_json_object_has_only_keys(input, allowed_keys,
                                      sizeof(allowed_keys) / sizeof(allowed_keys[0]))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported review setting key");
        goto done;
    }
    if (!settings_init(&settings, error)) goto done;
    settings_initialized = true;
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    transaction_active = true;
    if (!vr_db_transaction_query(transaction, lock_query, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!normalize_current_settings(database, transaction, true, true,
                                    &settings, error)) goto done;

    if (vr_json_object_has(input, "enabled")) {
        settings.enabled = vr_json_object_bool(input, "enabled", &enabled)
            ? enabled : true;
    }
    if (vr_json_object_has(input, "blocked_words")) {
        words_clear(&settings.blocked_words);
        if (!normalize_words_value(&settings.blocked_words, input,
                                   "blocked_words", error)) goto done;
    }
    if (vr_json_object_has(input, "ai_rules")) {
        char *rules = NULL;
        size_t rules_length = 0U;
        if (!normalize_rules_value(input, "ai_rules", &rules,
                                   &rules_length, error)) goto done;
        free(settings.ai_rules);
        settings.ai_rules = rules;
        settings.ai_rules_length = rules_length;
    }
    if (!build_settings_json(&settings, &normalized_json,
                             &normalized_json_length, error)) goto done;
    parameters[0] = "publish.review.settings";
    parameters[1] = normalized_json;
    if (!vr_db_transaction_query(transaction, persist_query, 2,
                                 parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, invalidate_query, 0,
                                 NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        transaction_active = false;
        goto done;
    }
    transaction = NULL;
    transaction_active = false;
    if (!copy_public_json(normalized_json, normalized_json_length,
                          json, json_length, error)) goto done;
    succeeded = true;

done:
    vr_db_result_free(result);
    if (transaction_active) vr_db_transaction_rollback(transaction);
    vr_json_document_free(input);
    if (settings_initialized) settings_clear(&settings);
    free(normalized_json);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}
