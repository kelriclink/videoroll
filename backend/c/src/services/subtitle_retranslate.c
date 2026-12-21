#define _POSIX_C_SOURCE 200809L

#include "subtitle_request.h"

#include "videoroll/crypto.h"
#include "videoroll/secret_compat.h"
#include "videoroll/storage.h"

#include <curl/curl.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define SNAPSHOT_LIMIT (8U * 1024U * 1024U)
#define SNAPSHOT_CUE_LIMIT 5000U
#define RETRANSLATE_LIMIT 500U

static bool invalid(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s", message);
    return false;
}

static bool conflict(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_CONFLICT, "%s", message);
    return false;
}

static const char *json_string(const vr_json_document *doc, vr_json_value value,
                               size_t *length) {
    const char *text = NULL;
    size_t size = 0U;
    if (!vr_json_value_is_string(doc, value, &text, &size)) return NULL;
    if (length != NULL) *length = size;
    return text;
}

static vr_json_value object_value(const vr_json_document *doc, vr_json_value object,
                                  const char *key) {
    if (object == NULL) return NULL;
    return vr_json_object_get_value(doc, object, key);
}

static const char *object_string(const vr_json_document *doc, vr_json_value object,
                                 const char *key) {
    size_t length;
    const char *text = json_string(doc, object_value(doc, object, key), &length);
    return text != NULL && memchr(text, '\0', length) == NULL ? text : NULL;
}

static const char *selection_string(const vr_json_document *doc, vr_json_value object,
                                    const char *key) {
    static const char embedded_nul[] = "\001";
    size_t length;
    const char *text = json_string(doc, object_value(doc, object, key), &length);
    if (text == NULL) return NULL;
    return memchr(text, '\0', length) == NULL ? text : embedded_nul;
}

static bool string_true(const vr_json_document *doc, vr_json_value object,
                        const char *key) {
    bool value = false;
    return vr_json_value_is_bool(doc, object_value(doc, object, key), &value) && value;
}

static bool exact_source_key(const char *task, const char *job, const char *key,
                             vr_error *error) {
    char expected[128];
    int size = snprintf(expected, sizeof(expected), "v2/sub/%s/%s/segments.json", task, job);
    if (size < 0 || (size_t)size >= sizeof(expected) || strcmp(expected, key) != 0)
        return conflict(error, "base snapshot must be a task-owned native Rust segments.json");
    return true;
}

static bool validate_base_key(const char *task, const char *key, vr_error *error) {
    char prefix[64], job_id[37];
    int size = snprintf(prefix, sizeof(prefix), "v2/sub/%s/", task);
    size_t prefix_length;
    char normalized[37];
    if (size < 0 || (size_t)size >= sizeof(prefix)) return invalid(error, "base snapshot key invalid");
    prefix_length = (size_t)size;
    if (strlen(key) != prefix_length + 36U + 1U + sizeof("segments.json") - 1U ||
        strncmp(key, prefix, prefix_length) != 0 || key[prefix_length + 36U] != '/' ||
        strcmp(key + prefix_length + 37U, "segments.json") != 0) {
        return invalid(error, "base snapshot must be a task-owned native Rust segments.json");
    }
    memcpy(job_id, key + prefix_length, 36U);
    job_id[36] = '\0';
    if (!vr_subtitle_uuid(job_id, 36U, normalized))
        return invalid(error, "base snapshot job id invalid");
    return true;
}

static int compare_index(const void *left, const void *right) {
    int64_t a = *(const int64_t *)left;
    int64_t b = *(const int64_t *)right;
    return (a > b) - (a < b);
}

static bool select_indices(const vr_json_document *doc, vr_json_value raw,
                           size_t total, char **json, vr_error *error) {
    size_t count = vr_json_value_size(doc, raw);
    int64_t *values = NULL;
    size_t selected = 0U, unique = 0U, capacity;
    char *output = NULL;
    size_t used = 0U;
    *json = NULL;
    if (!vr_json_value_is_array(doc, raw) || count == 0U || count > SNAPSHOT_CUE_LIMIT)
        return invalid(error, "indices must contain 1..5000 entries");
    values = calloc(count, sizeof(*values));
    if (values == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to validate subtitle indices");
        return false;
    }
    for (size_t i = 0U; i < count; ++i) {
        int64_t value;
        if (!vr_json_value_i64(doc, vr_json_array_get_value(doc, raw, i), &value)) {
            free(values);
            return invalid(error, "selective indices must be integers");
        }
        if (value > 0) values[selected++] = value;
    }
    qsort(values, selected, sizeof(*values), compare_index);
    for (size_t i = 0U; i < selected; ++i) {
        if (unique == 0U || values[i] != values[unique - 1U]) values[unique++] = values[i];
    }
    if (unique == 0U || unique > RETRANSLATE_LIMIT) {
        free(values);
        return invalid(error, "at least one and at most 500 selected subtitle indices required");
    }
    if ((uint64_t)values[unique - 1U] > (uint64_t)total) {
        free(values);
        return invalid(error, "selected subtitle index exceeds aligned snapshot");
    }
    capacity = unique * 24U + 3U;
    output = malloc(capacity);
    if (output == NULL) {
        free(values);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize subtitle indices");
        return false;
    }
    output[used++] = '[';
    for (size_t i = 0U; i < unique; ++i) {
        int written = snprintf(output + used, capacity - used, "%s%" PRId64,
                               i == 0U ? "" : ",", values[i]);
        if (written < 0 || (size_t)written >= capacity - used) {
            free(values);
            free(output);
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize subtitle indices");
            return false;
        }
        used += (size_t)written;
    }
    output[used++] = ']';
    output[used] = '\0';
    free(values);
    *json = output;
    return true;
}

static bool parse_cue_array(const vr_json_document *doc, vr_json_value cues,
                            size_t *count, const char *field, vr_error *error) {
    *count = vr_json_value_size(doc, cues);
    if (!vr_json_value_is_array(doc, cues)) return invalid(error, field);
    for (size_t i = 0U; i < *count; ++i) {
        vr_json_value cue = vr_json_array_get_value(doc, cues, i);
        size_t text_length = 0U;
        const char *text = json_string(doc, object_value(doc, cue, "text"), &text_length);
        vr_json_value secondary = object_value(doc, cue, "secondary_text");
        vr_json_value confidence = object_value(doc, cue, "confidence");
        double score;
        if (!vr_json_value_is_object(doc, cue) ||
            !vr_json_value_u64(doc, object_value(doc, cue, "start_ms"), &(uint64_t){0}) ||
            !vr_json_value_u64(doc, object_value(doc, cue, "end_ms"), &(uint64_t){0}) ||
            text == NULL)
            return invalid(error, field);
        if (secondary != NULL && !vr_json_value_is_null(doc, secondary) &&
            json_string(doc, secondary, NULL) == NULL)
            return invalid(error, field);
        if (confidence != NULL && !vr_json_value_is_null(doc, confidence) &&
            !vr_json_value_number(doc, confidence, &score))
            return invalid(error, field);
    }
    return true;
}

static bool validate_cue_array(const vr_json_document *doc, vr_json_value cues,
                               vr_error *error) {
    size_t count = vr_json_value_size(doc, cues);
    for (size_t i = 0U; i < count; ++i) {
        vr_json_value cue = vr_json_array_get_value(doc, cues, i);
        uint64_t start, end;
        size_t text_length = 0U;
        const char *text = json_string(doc, object_value(doc, cue, "text"), &text_length);
        if (!vr_json_value_u64(doc, object_value(doc, cue, "start_ms"), &start) ||
            !vr_json_value_u64(doc, object_value(doc, cue, "end_ms"), &end)) {
            return invalid(error, "invalid subtitle cue");
        }
        if (start >= end) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid timing for cue %zu", i);
            return false;
        }
        if (text == NULL || text_length > 20000U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cue %zu too long", i);
            return false;
        }
    }
    return true;
}

static bool load_snapshot(const char *root, const char *key,
                          char digest[65], size_t *total, vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    char *bytes = NULL;
    size_t length = 0U, source_count = 0U, translated_count = 0U;
    unsigned char hash[32];
    vr_json_document *doc = NULL;
    bool okay = false;
    if (!vr_storage_read_file(root, key, SNAPSHOT_LIMIT, &bytes, &length, error)) {
        if (strcmp(error->message, "storage file exceeds the read budget") == 0)
            invalid(error, "subtitle snapshot empty or too large");
        else if (error->code == VR_ERROR_NOT_FOUND)
            vr_error_set(error, VR_ERROR_INTERNAL, "subtitle snapshot file is unavailable");
        goto done;
    }
    if (length == 0U) {
        invalid(error, "subtitle snapshot empty or too large");
        goto done;
    }
    if (!vr_crypto_sha256((const unsigned char *)bytes, length, hash)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to hash subtitle snapshot");
        goto done;
    }
    for (size_t i = 0U; i < sizeof(hash); ++i) {
        digest[2U * i] = hex[hash[i] >> 4U];
        digest[2U * i + 1U] = hex[hash[i] & 15U];
    }
    digest[64] = '\0';
    if (!vr_json_parse(bytes, length, SNAPSHOT_LIMIT, &doc, error)) {
        invalid(error, "subtitle snapshot has invalid JSON");
        goto done;
    }
    vr_json_value metadata = vr_json_root_value(doc);
    if (!vr_json_value_is_object(doc, metadata) || !string_true(doc, metadata, "translation")) {
        conflict(error, "full translated subtitle snapshot required");
        goto done;
    }
    vr_json_value source = object_value(doc, metadata, "source");
    vr_json_value translated = object_value(doc, metadata, "translated");
    if (!parse_cue_array(doc, source, &source_count,
                         "subtitle source snapshot missing or invalid", error) ||
        !parse_cue_array(doc, translated, &translated_count,
                         "subtitle aligned translations missing or invalid", error)) goto done;
    if (source_count != translated_count) {
        conflict(error, "subtitle source and translated segments are not aligned");
        goto done;
    }
    if (source_count == 0U || source_count > SNAPSHOT_CUE_LIMIT) {
        conflict(error, "subtitle source and translated segments are not aligned");
        goto done;
    }
    if (!validate_cue_array(doc, source, error) ||
        !validate_cue_array(doc, translated, error)) goto done;
    for (size_t i = 0U; i < source_count; ++i) {
        vr_json_value left = vr_json_array_get_value(doc, source, i);
        vr_json_value right = vr_json_array_get_value(doc, translated, i);
        uint64_t a_start, a_end, b_start, b_end;
        size_t a_length = 0U, b_length = 0U;
        const char *a_text = json_string(doc, object_value(doc, left, "text"), &a_length);
        const char *b_text = json_string(doc, object_value(doc, right, "text"), &b_length);
        if (!vr_json_value_u64(doc, object_value(doc, left, "start_ms"), &a_start) ||
            !vr_json_value_u64(doc, object_value(doc, left, "end_ms"), &a_end) ||
            !vr_json_value_u64(doc, object_value(doc, right, "start_ms"), &b_start) ||
            !vr_json_value_u64(doc, object_value(doc, right, "end_ms"), &b_end) ||
            a_start != b_start || a_end != b_end || a_text == NULL || b_text == NULL ||
            !vr_subtitle_nonblank(a_text, a_length) || !vr_subtitle_nonblank(b_text, b_length)) {
            conflict(error, "subtitle timing or content no longer aligns");
            goto done;
        }
    }
    *total = source_count;
    okay = true;
done:
    vr_json_document_free(doc);
    free(bytes);
    return okay;
}

static bool local_host(const char *host) {
    return strcasecmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0 ||
           strcmp(host, "::1") == 0 || strcmp(host, "[::1]") == 0;
}

static bool validate_endpoint(const char *value, bool index_endpoint, vr_error *error) {
    CURLU *url = NULL;
    char *scheme = NULL, *host = NULL, *user = NULL, *password = NULL;
    CURLUcode result;
    bool okay = false;
    const char *allowed_value = value;
    if (allowed_value == NULL || *allowed_value == '\0' || strlen(allowed_value) > 8192U) {
        return invalid(error, index_endpoint ? "Index URL invalid" : "translation base URL invalid");
    }
    url = curl_url();
    if (url == NULL || curl_url_set(url, CURLUPART_URL, allowed_value, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK || host == NULL || host[0] == '\0') {
        invalid(error, index_endpoint ? "Index URL invalid" : "translation base URL invalid");
        goto done;
    }
    result = curl_url_get(url, CURLUPART_USER, &user, 0U);
    bool has_user = result == CURLUE_OK && user != NULL && user[0] != '\0';
    result = curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    bool has_password = result == CURLUE_OK;
    if (index_endpoint) {
        bool official = strcmp(scheme, "https") == 0 &&
                        strcmp(host, "index-translate.bilibili.com") == 0;
        bool loopback = strcmp(scheme, "http") == 0 && local_host(host);
        okay = (official || loopback) && !has_user && !has_password;
        if (!okay) invalid(error, "Index endpoint must be official HTTPS or local loopback");
    } else {
        bool secure = strcmp(scheme, "https") == 0;
        bool loopback = strcmp(scheme, "http") == 0 && local_host(host);
        okay = (secure || loopback) && !has_user && !has_password;
        if (!okay) invalid(error, "translation base URL requires HTTPS or loopback");
    }
done:
    if (scheme != NULL) curl_free(scheme);
    if (host != NULL) curl_free(host);
    if (user != NULL) curl_free(user);
    if (password != NULL) curl_free(password);
    if (url != NULL) curl_url_cleanup(url);
    return okay;
}

static char *trimmed_copy(const char *value) {
    const unsigned char *start = (const unsigned char *)(value == NULL ? "" : value);
    const unsigned char *end = start + strlen((const char *)start);
    while (start < end && isspace(*start)) ++start;
    while (end > start && isspace(end[-1])) --end;
    size_t length = (size_t)(end - start);
    char *copy = malloc(length + 1U);
    if (copy == NULL) return NULL;
    memcpy(copy, start, length);
    copy[length] = '\0';
    return copy;
}

static const char *inherited_string(const vr_json_document *source_doc,
                                    vr_json_value source, const char *key,
                                    const vr_json_document *global_doc,
                                    vr_json_value global) {
    const char *value = selection_string(source_doc, source, key);
    return value != NULL ? value : selection_string(global_doc, global, key);
}

static bool positive_setting(const vr_json_document *doc, vr_json_value value,
                             uint64_t *number) {
    static const uint64_t safe_limit = UINT64_C(9007199254740991);
    uint64_t parsed;
    if (vr_json_value_u64(doc, value, &parsed)) {
        if (parsed >= 1U && parsed <= safe_limit) {
            *number = parsed;
            return true;
        }
        return false;
    }
    size_t length = 0U;
    const char *text = json_string(doc, value, &length);
    if (text == NULL || length == 0U || length > 16U) return false;
    parsed = 0U;
    for (size_t i = 0U; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9' || parsed > (safe_limit - (uint64_t)(text[i] - '0')) / 10U)
            return false;
        parsed = parsed * 10U + (uint64_t)(text[i] - '0');
    }
    if (parsed == 0U) return false;
    *number = parsed;
    return true;
}

static bool validate_openai_provider(vr_db_transaction *tx,
                                     const vr_json_document *source_doc,
                                     vr_json_value subtitle,
                                     const vr_json_document *global_doc,
                                     vr_json_value global,
                                     vr_error *error) {
    static const char catalog_sql[] =
        "SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),"
        "'{}'::jsonb)::text";
    vr_db_result *catalog_row = NULL;
    vr_json_document *catalog_doc = NULL;
    const char *profile_provider = selection_string(global_doc, global, "translate_model_provider_id");
    const char *profile_model = selection_string(global_doc, global, "translate_model_id");
    const char *saved_provider = inherited_string(source_doc, subtitle,
        "translate_model_provider_id", global_doc, global);
    const char *saved_model = inherited_string(source_doc, subtitle,
        "translate_model_id", global_doc, global);
    char *provider_input = NULL, *model_input = NULL, *global_provider = NULL;
    char *global_model = NULL, *provider_id = NULL, *model_id = NULL;
    char *plain_secret = NULL;
    size_t secret_length = 0U;
    bool okay = false;
    if (!vr_db_transaction_query(tx, catalog_sql, 0, NULL, &catalog_row, error)) goto done;
    const char *catalog_json = vr_db_result_rows(catalog_row) == 1U
        ? vr_db_result_value(catalog_row, 0U, 0U, NULL) : NULL;
    if (catalog_json == NULL ||
        !vr_json_parse(catalog_json, strlen(catalog_json),
                       8U * 1024U * 1024U, &catalog_doc, error)) {
        if (error->code == VR_ERROR_NONE) invalid(error, "invalid translation provider catalog");
        goto done;
    }
    provider_input = trimmed_copy(saved_provider);
    model_input = trimmed_copy(saved_model);
    global_provider = trimmed_copy(profile_provider);
    global_model = trimmed_copy(profile_model);
    if (provider_input == NULL || model_input == NULL || global_provider == NULL || global_model == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to resolve translation model selection");
        goto done;
    }
    bool inherited = provider_input[0] == '\0' || strcmp(provider_input, "legacy") == 0;
    provider_id = strdup(inherited ? global_provider : provider_input);
    model_id = strdup((inherited || (model_input[0] == '\0' &&
                     strcmp(provider_input, global_provider) == 0)) ? global_model : model_input);
    if (provider_id == NULL || model_id == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to resolve translation model selection");
        goto done;
    }
    if (provider_id[0] == '\0' || strcmp(provider_id, "legacy") == 0 || model_id[0] == '\0') {
        invalid(error, "select a model in the global model service settings");
        goto done;
    }
    if (strcmp(provider_id, "index_translate") == 0) {
        invalid(error, "Index-Translate must use its own API adapter, not an OpenAI provider");
        goto done;
    }
    vr_json_value catalog_root = vr_json_root_value(catalog_doc);
    vr_json_value providers = object_value(catalog_doc, catalog_root, "providers");
    bool provider_array = vr_json_value_is_array(catalog_doc, providers);
    if (provider_array && vr_json_value_size(catalog_doc, providers) > 200U) {
        invalid(error, "provider catalog exceeds configured limit");
        goto done;
    }
    vr_json_value entry = NULL;
    for (size_t i = 0U; provider_array && i < vr_json_value_size(catalog_doc, providers); ++i) {
        vr_json_value candidate = vr_json_array_get_value(catalog_doc, providers, i);
        const char *candidate_id = object_string(catalog_doc, candidate, "id");
        if (candidate_id != NULL && strcmp(candidate_id, provider_id) == 0) {
            entry = candidate;
            break;
        }
    }
    if (entry == NULL) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "selected translation provider was removed");
        goto done;
    }
    vr_json_value models = object_value(catalog_doc, entry, "models");
    vr_json_value model = NULL;
    if (vr_json_value_is_array(catalog_doc, models)) {
        for (size_t i = 0U; i < vr_json_value_size(catalog_doc, models); ++i) {
            vr_json_value candidate = vr_json_array_get_value(catalog_doc, models, i);
            const char *candidate_id = object_string(catalog_doc, candidate, "id");
            if (candidate_id != NULL && strcmp(candidate_id, model_id) == 0) {
                model = candidate;
                break;
            }
        }
    }
    if (model == NULL) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "selected translation model was removed");
        goto done;
    }
    const char *api_type = selection_string(catalog_doc, entry, "api_type");
    if (api_type == NULL) api_type = "openai";
    if (strcmp(api_type, "openai") != 0 && strcmp(api_type, "cerebras") != 0) {
        invalid(error, "unsupported translation provider API type");
        goto done;
    }
    uint64_t context, output;
    bool has_context = positive_setting(catalog_doc, object_value(catalog_doc, model, "context_window"), &context);
    bool has_output = positive_setting(catalog_doc, object_value(catalog_doc, model, "max_output_tokens"), &output);
    if (has_context && has_output && output >= context) {
        invalid(error, "model maximum output must fit into context");
        goto done;
    }
    const char *base = selection_string(catalog_doc, entry, "base_url");
    if (base == NULL) {
        invalid(error, "translation provider base_url absent");
        goto done;
    }
    if (!validate_endpoint(base, false, error)) goto done;
    size_t encoded_length = 0U;
    const char *encoded = json_string(catalog_doc,
        object_value(catalog_doc, entry, "api_key_enc"), &encoded_length);
    if (encoded == NULL) {
        encoded = "";
        encoded_length = 0U;
    }
    if (!vr_secret_compat_decode(encoded, encoded_length, &plain_secret, &secret_length, error)) goto done;
    if (secret_length > 16384U ||
        (secret_length > 0U && (plain_secret == NULL ||
         memchr(plain_secret, '\r', secret_length) != NULL ||
         memchr(plain_secret, '\n', secret_length) != NULL))) {
        invalid(error, "invalid stored translation token");
        goto done;
    }
    okay = true;
done:
    if (catalog_row != NULL) vr_db_result_free(catalog_row);
    vr_json_document_free(catalog_doc);
    free(provider_input);
    free(model_input);
    free(global_provider);
    free(global_model);
    free(provider_id);
    free(model_id);
    if (plain_secret != NULL) vr_secret_compat_free(plain_secret, secret_length);
    return okay;
}

static bool validate_provider(vr_db_transaction *tx, const char *provider,
                              const vr_json_document *source_doc,
                              vr_json_value subtitle, vr_error *error) {
    static const char global_sql[] =
        "SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),"
        "'{}'::jsonb)::text";
    vr_db_result *global_row = NULL;
    vr_json_document *global_doc = NULL;
    const char *global_json;
    bool okay = false;
    if (strcmp(provider, "openai") != 0 && strcmp(provider, "index_translate") != 0)
        return conflict(error, "selective retranslation requires a real OpenAI or Index translation provider");
    if (!vr_db_transaction_query(tx, global_sql, 0, NULL, &global_row, error)) goto done;
    global_json = vr_db_result_value(global_row, 0U, 0U, NULL);
    if (global_json == NULL || !vr_json_parse(global_json, strlen(global_json),
                                              8U * 1024U * 1024U, &global_doc, error)) {
        invalid(error, "invalid translation profile settings");
        goto done;
    }
    if (strcmp(provider, "index_translate") == 0) {
        const char *endpoint = getenv("VIDEOROLL_V2_INDEX_ENDPOINT");
        if (endpoint == NULL) endpoint = "https://index-translate.bilibili.com/v1/chat/completions";
        okay = validate_endpoint(endpoint, true, error);
    } else {
        okay = validate_openai_provider(tx, source_doc, subtitle,
                                        global_doc, vr_json_root_value(global_doc), error);
    }
done:
    if (global_row != NULL) vr_db_result_free(global_row);
    vr_json_document_free(global_doc);
    return okay;
}

bool vr_subtitle_retranslate_prepare(vr_db_transaction *tx, const char *root,
                                     const vr_subtitle_request *request,
                                     char **overrides, vr_error *error) {
    static const char busy_sql[] =
        "SELECT EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid"
        " AND status::text IN ('queued','running'))";
    static const char source_sql[] =
        "SELECT a.storage_key,j.id::text,w.configuration::text FROM assets a"
        " JOIN vr2_jobs j ON j.task_id=a.task_id AND a.storage_key=('v2/sub/'||a.task_id::text||'/'||j.id::text||'/segments.json')"
        " JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE a.task_id=$1::uuid AND a.kind='segments_json'::asset_kind"
        " AND j.stage='subtitle' AND j.state='succeeded' AND ($2::text IS NULL OR a.storage_key=$2)"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1";
    static const char srt_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid"
        " AND kind='subtitle_srt'::asset_kind AND storage_key=$2)";
    static const char overrides_sql[] =
        "SELECT jsonb_build_object('selective_retranslate',jsonb_build_object("
        "'indices',$1::jsonb,'base_segments_key',$2::text,'base_sha256',$3::text,'source_job_id',$4::uuid),"
        "'subtitle',$5::jsonb||jsonb_build_object('translate_provider',$6::text,'translate_enabled',true),"
        "'standalone_subtitle_runtime_profile',false,'auto_publish',false,'auto_publish_platforms','[]'::jsonb)::text";
    vr_db_result *row = NULL, *asset = NULL, *override_row = NULL;
    vr_json_document *source_doc = NULL;
    char *indices_json = NULL, *subtitle_json = NULL, *snapshot_digest = NULL;
    char *provider = NULL;
    char srt_key[160];
    size_t total = 0U, subtitle_length = 0U;
    bool okay = false;
    *overrides = NULL;
    if (request->base_segments_key != NULL &&
        !validate_base_key(request->task_id, request->base_segments_key, error)) goto done;
    if (!vr_db_transaction_query(tx, busy_sql, 1,
                                 (const char *const[]){request->task_id}, &row, error)) goto done;
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0) {
        conflict(error, "original subtitle job still owns the task");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(tx, source_sql, 2,
            (const char *const[]){request->task_id, request->base_segments_key}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        conflict(error, "no confirmed native aligned translation snapshot; run full translation first");
        goto done;
    }
    const char *key = vr_db_result_value(row, 0U, 0U, NULL);
    const char *job_id = vr_db_result_value(row, 0U, 1U, NULL);
    const char *configuration = vr_db_result_value(row, 0U, 2U, NULL);
    if (key == NULL || job_id == NULL || configuration == NULL ||
        !exact_source_key(request->task_id, job_id, key, error)) goto done;
    snapshot_digest = strdup("");
    if (snapshot_digest == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to load subtitle snapshot");
        goto done;
    }
    char digest[65];
    if (!load_snapshot(root, key, digest, &total, error)) goto done;
    free(snapshot_digest);
    snapshot_digest = strdup(digest);
    if (snapshot_digest == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to retain subtitle snapshot digest");
        goto done;
    }
    if (!select_indices(request->document, request->selective_indices, total,
                        &indices_json, error)) goto done;
    size_t key_length = strlen(key);
    if (key_length < sizeof("segments.json") - 1U ||
        strcmp(key + key_length - (sizeof("segments.json") - 1U), "segments.json") != 0 ||
        key_length - (sizeof("segments.json") - 1U) + sizeof("subtitle.srt") > sizeof(srt_key)) {
        conflict(error, "aligned subtitle snapshot is missing its SRT asset");
        goto done;
    }
    memcpy(srt_key, key, key_length - (sizeof("segments.json") - 1U));
    memcpy(srt_key + key_length - (sizeof("segments.json") - 1U),
           "subtitle.srt", sizeof("subtitle.srt"));
    if (!vr_db_transaction_query(tx, srt_sql, 2,
            (const char *const[]){request->task_id, srt_key}, &asset, error)) goto done;
    if (strcmp(vr_db_result_value(asset, 0U, 0U, NULL), "t") != 0) {
        conflict(error, "aligned subtitle snapshot is missing its SRT asset");
        goto done;
    }
    vr_db_result_free(asset);
    asset = NULL;
    uint64_t file_size;
    int descriptor = vr_storage_open_file(root, srt_key, &file_size, error);
    if (descriptor < 0) {
        conflict(error, "aligned subtitle snapshot is missing its SRT asset");
        goto done;
    }
    (void)close(descriptor);
    (void)file_size;
    if (!vr_json_parse(configuration, strlen(configuration), 8U * 1024U * 1024U,
                       &source_doc, error)) goto done;
    vr_json_value source_root = vr_json_root_value(source_doc);
    vr_json_value subtitle = object_value(source_doc, source_root, "subtitle");
    static const char empty_object[] = "{}";
    if (subtitle == NULL) {
        subtitle_json = strdup(empty_object);
    } else {
        if (!vr_json_value_is_object(source_doc, subtitle)) {
            invalid(error, "previous subtitle config invalid");
            goto done;
        }
        if (!vr_json_value_write(source_doc, subtitle, VR_SUBTITLE_OVERRIDES_LIMIT,
                                 &subtitle_json, &subtitle_length, error)) goto done;
    }
    if (subtitle_json == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy previous subtitle config");
        goto done;
    }
    (void)subtitle_length;
    vr_db_result *global_row = NULL;
    static const char profile_sql[] =
        "SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),"
        "'{}'::jsonb)::text";
    vr_json_document *global_doc = NULL;
    if (!vr_db_transaction_query(tx, profile_sql, 0, NULL, &global_row, error)) goto done;
    const char *global_json = vr_db_result_value(global_row, 0U, 0U, NULL);
    if (global_json == NULL || !vr_json_parse(global_json, strlen(global_json),
            8U * 1024U * 1024U, &global_doc, error)) {
        vr_db_result_free(global_row);
        vr_json_document_free(global_doc);
        invalid(error, "invalid translation profile settings");
        goto done;
    }
    const char *provider_value = selection_string(source_doc, subtitle, "translate_provider");
    if (provider_value == NULL)
        provider_value = selection_string(global_doc, vr_json_root_value(global_doc), "translate_provider");
    if (provider_value == NULL) provider_value = "openai";
    provider = strdup(provider_value);
    vr_json_document_free(global_doc);
    vr_db_result_free(global_row);
    if (provider == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to resolve subtitle provider");
        goto done;
    }
    bool provider_ok = validate_provider(tx, provider, source_doc, subtitle, error);
    if (!provider_ok) goto done;
    if (!vr_db_transaction_query(tx, overrides_sql, 6,
            (const char *const[]){indices_json, key, snapshot_digest, job_id,
                                  subtitle_json, provider}, &override_row, error)) {
        goto done;
    }
    size_t result_length;
    const char *json = vr_db_result_value(override_row, 0U, 0U, &result_length);
    if (json == NULL || (*overrides = malloc(result_length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize selective subtitle job");
        goto done;
    }
    memcpy(*overrides, json, result_length + 1U);
    okay = true;
done:
    if (row != NULL) vr_db_result_free(row);
    if (asset != NULL) vr_db_result_free(asset);
    if (override_row != NULL) vr_db_result_free(override_row);
    vr_json_document_free(source_doc);
    free(indices_json);
    free(subtitle_json);
    free(snapshot_digest);
    free(provider);
    if (!okay) {
        free(*overrides);
        *overrides = NULL;
    }
    return okay;
}
