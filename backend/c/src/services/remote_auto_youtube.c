#define _POSIX_C_SOURCE 200809L

#include "videoroll/remote_auto_youtube.h"

#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/youtube_sources.h"
#include "videoroll/task_publish_reconcile.h"
#include "workflow_start_private.h"
#include "v2_auto_youtube_private.h"

#include <curl/curl.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VR_REMOTE_MAX_KEY 255U
#define VR_REMOTE_MAX_BEARER 512U
#define VR_REMOTE_MAX_BODY (32U * 1024U)
#define VR_REMOTE_MAX_ACTIVE 4LL
#define VR_REMOTE_MAX_PER_MINUTE 60LL
#define VR_REMOTE_MAX_HASH_CHECKS 8U

static atomic_uint hash_checks_active;

typedef enum {
    VR_REMOTE_RESERVE_NEW = 0,
    VR_REMOTE_RESERVE_REPLAY,
    VR_REMOTE_RESERVE_CONFLICT,
    VR_REMOTE_RESERVE_RATE_LIMITED,
    VR_REMOTE_RESERVE_ERROR
} vr_remote_reserve_result;

typedef struct {
    char task_id[37];
    char workflow_id[37];
    bool deduped;
} vr_remote_dispatch;

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    switch (error->code) {
    case VR_ERROR_INVALID_ARGUMENT: return 400;
    case VR_ERROR_NOT_FOUND: return 404;
    case VR_ERROR_CONFLICT: return 409;
    case VR_ERROR_LOCK_BUSY: return 429;
    case VR_ERROR_UNAVAILABLE: return 503;
    default: return 500;
    }
}

static bool tx_query(vr_db_transaction *transaction, const char *sql,
                     int parameter_count, const char *const parameters[],
                     vr_db_result **result, vr_error *error) {
    return vr_db_transaction_query(transaction, sql, parameter_count,
                                   parameters, result, error);
}

static bool execute_tx(vr_db_transaction *transaction, const char *sql,
                       int parameter_count, const char *const parameters[],
                       vr_error *error) {
    vr_db_result *result = NULL;
    if (!tx_query(transaction, sql, parameter_count, parameters, &result, error)) {
        return false;
    }
    vr_db_result_free(result);
    return true;
}

static bool copy_db_text(vr_db_result *result, size_t row, size_t column,
                         char **output, vr_error *error) {
    const char *value;
    size_t length = 0U;
    char *copy;
    *output = NULL;
    if (vr_db_result_is_null(result, row, column)) return true;
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length == SIZE_MAX) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned invalid text");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy database text");
        return false;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    *output = copy;
    return true;
}

static bool hex_encode(const unsigned char *input, size_t input_length,
                       char *output, size_t output_capacity) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    if (input == NULL || output == NULL || input_length > (SIZE_MAX - 1U) / 2U ||
        output_capacity < input_length * 2U + 1U) return false;
    for (index = 0U; index < input_length; ++index) {
        output[index * 2U] = digits[input[index] >> 4U];
        output[index * 2U + 1U] = digits[input[index] & 0x0fU];
    }
    output[input_length * 2U] = '\0';
    return true;
}

static bool load_remote_hash(vr_db_pool *database, char output[512],
                             vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    size_t length = 0U;
    output[0] = '\0';
    if (!vr_db_query_params(database,
                            "SELECT CASE WHEN jsonb_typeof(value_json->'token_hash')='string' "
                            "AND octet_length(value_json->>'token_hash')<512 THEN value_json->>'token_hash' END,"
                            " CASE WHEN jsonb_typeof(value_json->'token_hash')='string' "
                            "AND octet_length(value_json->>'token_hash')>=512 THEN 't' ELSE 'f' END "
                            "FROM app_settings WHERE key='remote.api'",
                            0, NULL, &result, error)) return false;
    if(vr_db_result_rows(result)>0U){
        const char *over=vr_db_result_value(result,0U,1U,NULL);
        if(!over||strcmp(over,"f")!=0){
            vr_db_result_free(result);
            vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"stored remote API token hash exceeds its limit");
            return false;
        }
    }
    if (vr_db_result_rows(result) > 0U && !vr_db_result_is_null(result, 0U, 0U)) {
        value = vr_db_result_value(result, 0U, 0U, &length);
        if (value == NULL || length >= 512U) {
            vr_db_result_free(result);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "stored remote API token hash exceeds its limit");
            return false;
        }
        memcpy(output, value, length);
        output[length] = '\0';
    }
    vr_db_result_free(result);
    vr_error_clear(error);
    return true;
}

static bool parse_bearer(const char *header, const char **token,
                         size_t *token_length) {
    const char *separator;
    const unsigned char *cursor;
    size_t length;
    if (header == NULL || token == NULL || token_length == NULL) return false;
    separator = strchr(header, ' ');
    if (separator == NULL || (size_t)(separator - header) != 6U ||
        strncasecmp(header, "Bearer", 6U) != 0) return false;
    *token = separator + 1;
    length = strlen(*token);
    if (length == 0U || length > VR_REMOTE_MAX_BEARER) return false;
    cursor = (const unsigned char *)*token;
    if (cursor[0] <= 0x20U || cursor[length - 1U] <= 0x20U ||
        cursor[0] == 0x7fU || cursor[length - 1U] == 0x7fU) return false;
    while (*cursor != '\0') {
        /* HeaderValue::to_str accepts visible ASCII only. */
        if (*cursor < 0x20U || *cursor > 0x7eU) return false;
        ++cursor;
    }
    *token_length = length;
    return true;
}

static bool acquire_hash_slot(void) {
    unsigned int active = atomic_load_explicit(&hash_checks_active, memory_order_relaxed);
    for (;;) {
        if (active >= VR_REMOTE_MAX_HASH_CHECKS) return false;
        if (atomic_compare_exchange_weak_explicit(&hash_checks_active, &active,
                                                  active + 1U,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed)) return true;
    }
}

static bool authenticate(vr_db_pool *database, const char *authorization,
                         char token_digest[65], int *status, vr_error *error) {
    char stored[512] = {0};
    const char *token = NULL;
    size_t token_length = 0U;
    unsigned char digest[32];
    bool valid;
    *status = 500;
    if (!load_remote_hash(database, stored, error)) return false;
    if (stored[0] == '\0') {
        *status = 403;
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "forbidden: remote api token is not set");
        vr_crypto_clear(stored, sizeof(stored));
        return false;
    }
    if (!parse_bearer(authorization, &token, &token_length)) {
        *status = 401;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "not authorized");
        vr_crypto_clear(stored, sizeof(stored));
        return false;
    }
    if (!acquire_hash_slot()) {
        *status = 429;
        vr_error_set(error, VR_ERROR_LOCK_BUSY, "too many login attempts");
        vr_crypto_clear(stored, sizeof(stored));
        return false;
    }
    valid = vr_auth_password_hash_verify(token, token_length, stored);
    (void)atomic_fetch_sub_explicit(&hash_checks_active, 1U, memory_order_acq_rel);
    if (!valid) {
        *status = 401;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "not authorized");
        vr_crypto_clear(stored, sizeof(stored));
        return false;
    }
    if (!vr_crypto_sha256((const unsigned char *)token, token_length, digest) ||
        !hex_encode(digest, sizeof(digest), token_digest, 65U)) {
        vr_crypto_clear(digest, sizeof(digest));
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to derive remote token identity");
        vr_crypto_clear(stored, sizeof(stored));
        return false;
    }
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(stored, sizeof(stored));
    vr_error_clear(error);
    *status = 200;
    return true;
}

static bool has_header_control(const char *value, size_t length) {
    size_t index;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)value[index];
        if (byte < 0x20U || byte > 0x7eU) return true;
    }
    return false;
}

static bool normalized_key(const char *raw, char output[VR_REMOTE_MAX_KEY + 1U],
                           vr_error *error) {
    size_t start;
    size_t length;
    size_t raw_length;
    if (raw == NULL) raw = "";
    raw_length = strlen(raw);
    if (!vr_management_trim_unicode_space(raw, raw_length, &start, &length) ||
        length == 0U || length > VR_REMOTE_MAX_KEY ||
        has_header_control(raw + start, length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid input: Idempotency-Key header is required (1-255 bytes)");
        return false;
    }
    memcpy(output, raw + start, length);
    output[length] = '\0';
    return true;
}

static bool random_uuid(char output[37], char compact[33], vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t index;
    size_t output_index = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to generate a remote request identifier");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (index = 0U; index < sizeof(bytes); ++index) {
        compact[index * 2U] = digits[bytes[index] >> 4U];
        compact[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    compact[32] = '\0';
    for (index = 0U; index < 32U; ++index) {
        if (index == 8U || index == 12U || index == 16U || index == 20U)
            output[output_index++] = '-';
        output[output_index++] = compact[index];
    }
    output[output_index] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool proof_url(const char *value, size_t length, char **output,
                      bool legacy, vr_error *error) {
    size_t trim_start;
    size_t trim_length;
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
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy proof URL");
        return false;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    if (!vr_curl_runtime_init(error)) goto done;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse proof URL");
        goto done;
    }
    if (curl_url_set(url, CURLUPART_URL, copy, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK || host[0] == '\0') {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    const char *policy_error = legacy ? "proof URL must be HTTP(S) without credentials" : "invalid proof URL";
    if (strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, policy_error);
        goto done;
    }
    code = curl_url_get(url, CURLUPART_USER, &username, 0U);
    if (code == CURLUE_OK && username[0] != '\0') {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, policy_error);
        goto done;
    }
    if (code != CURLUE_OK && code != CURLUE_NO_USER) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    code = curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (code != CURLUE_NO_PASSWORD) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, policy_error);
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
    curl_url_cleanup(url);
    return valid;
}

/* serde RemoteRequest decodes every known typed field before license,
 * URL and proof semantics. First-key lookup must never admit a duplicate
 * known key to the idempotency ledger. Unknown keys (including duplicates)
 * retain the existing ignored behavior. This is a rejection-only guard:
 * the existing object-only/finite JSON parser and 32 KiB cap stay. */
static bool remote_request_shape(const vr_json_document *document,vr_error *error){
    if(!vr_json_root_is_object(document))goto invalid;
    static const char *const names[]={"url","license","proof_url","auto_publish"};
    vr_json_value root=vr_json_root_value(document);
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i){
        if(vr_json_object_key_count(document,names[i])>1U)goto invalid;
        vr_json_value v=vr_json_object_get_value(document,root,names[i]);
        if(!v){if(i==0U)goto invalid;continue;}
        if(i>=2U&&vr_json_value_is_null(document,v))continue;
        if(i==3U){
            bool value;
            if(!vr_json_value_is_bool(document,v,&value))goto invalid;
        }else{
            const char *value;size_t n;
            if(!vr_json_value_is_string(document,v,&value,&n))goto invalid;
        }
    }
    return true;
invalid:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,
                 "invalid input: remote YouTube request must be valid JSON");
    return false;
}

/* Pure testable shape admission, not semantic/authorization or dispatch. */
bool vr_remote_youtube_request_shape(const char *body,size_t length,vr_error *error){
    vr_json_document *doc=NULL;
    if(!vr_json_parse(body,length,VR_REMOTE_MAX_BODY,&doc,error)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,
                     "invalid input: remote YouTube request must be valid JSON");
        return false;
    }
    bool okay=remote_request_shape(doc,error);
    vr_json_document_free(doc);return okay;
}

static bool parse_request(const char *body, size_t body_length,
                          char **url, char **license, char **proof,
                          bool *has_auto_publish, bool *auto_publish,
                          char **canonical_json, char request_hash[65],
                          vr_error *error) {
    vr_json_document *document = NULL;
    vr_json_document *normalized = NULL;
    vr_json_document *canonical_document = NULL;
    const char *raw_url = NULL;
    const char *raw_license = NULL;
    const char *raw_proof = NULL;
    size_t url_length = 0U;
    size_t license_length = 0U;
    size_t proof_length = 0U;
    bool proof_field_is_string = false;
    vr_json_value auto_value;
    unsigned char digest[32];
    size_t canonical_length = 0U;
    size_t normalized_length = 0U;
    char *normalized_json = NULL;
    bool succeeded = false;
    *url = NULL;
    *license = NULL;
    *proof = NULL;
    *canonical_json = NULL;
    *has_auto_publish = false;
    *auto_publish = false;
    if (body == NULL) body = "";
    if (!vr_json_parse(body, body_length, VR_REMOTE_MAX_BODY, &document, error)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid input: remote YouTube request must be valid JSON");
        goto done;
    }
    if (!remote_request_shape(document,error)) goto done;
    if (!vr_json_object_string(document, "url", &raw_url, &url_length) ||
        memchr(raw_url, '\0', url_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "url must be a string");
        goto done;
    }
    if (vr_json_object_has(document, "license")) {
        if (!vr_json_object_string(document, "license", &raw_license, &license_length) ||
            memchr(raw_license, '\0', license_length) != NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "license must be a string");
            goto done;
        }
    } else {
        raw_license = "authorized";
        license_length = sizeof("authorized") - 1U;
    }
    if (!((license_length == 3U && memcmp(raw_license, "own", 3U) == 0) ||
          (license_length == 10U && memcmp(raw_license, "authorized", 10U) == 0) ||
          (license_length == 2U && memcmp(raw_license, "cc", 2U) == 0) ||
          (license_length == 7U && memcmp(raw_license, "unknown", 7U) == 0))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube license");
        goto done;
    }
    /* Original semantic precedence after typed decode: license -> URL -> proof.
     * Existing validators and successful canonical payload are unchanged. */
    *url = malloc(url_length + 1U);
    *license = malloc(license_length + 1U);
    if (*url == NULL || *license == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate remote YouTube request");
        goto done;
    }
    memcpy(*url, raw_url, url_length);
    (*url)[url_length] = '\0';
    memcpy(*license, raw_license, license_length);
    (*license)[license_length] = '\0';
    {
        char video_id[12];
        if (!vr_youtube_video_id_from_url(*url, video_id, error)) goto done;
    }
    if (vr_json_object_has(document, "proof_url") &&
        !vr_json_object_is_null(document, "proof_url")) {
        if (!vr_json_object_string(document, "proof_url", &raw_proof, &proof_length) ||
            !proof_url(raw_proof, proof_length, proof, false, error)) {
            if (error != NULL && error->code == VR_ERROR_NONE)
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "proof_url must be a string or null");
            goto done;
        }
        proof_field_is_string = true;
    }
    if (vr_json_object_has(document, "auto_publish")) {
        auto_value = vr_json_object_get_value(document, vr_json_root_value(document), "auto_publish");
        if (!vr_json_value_is_null(document, auto_value)) {
            if (!vr_json_value_is_bool(document, auto_value, auto_publish)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "auto_publish must be a boolean or null");
                goto done;
            }
            *has_auto_publish = true;
        }
    }
    if (!vr_json_parse("{}", 2U, 2U, &normalized, error) ||
        !vr_json_object_set_string(normalized, "url", *url, url_length, error) ||
        !vr_json_object_set_string(normalized, "license", *license, license_length, error)) goto done;
    if (!proof_field_is_string) {
        if (!vr_json_object_set_null(normalized, "proof_url", error)) goto done;
    } else if (!vr_json_object_set_string(normalized, "proof_url", raw_proof,
                                          proof_length, error)) goto done;
    if (!*has_auto_publish) {
        if (!vr_json_object_set_null(normalized, "auto_publish", error)) goto done;
    } else if (!vr_json_object_set_bool(normalized, "auto_publish", *auto_publish, error)) goto done;
    if (!vr_json_write(normalized, &normalized_json, &normalized_length, error) ||
        !vr_json_parse(normalized_json, normalized_length, VR_REMOTE_MAX_BODY,
                       &canonical_document, error) ||
        !vr_json_write_canonical(canonical_document, VR_REMOTE_MAX_BODY,
                                 canonical_json, &canonical_length, error) ||
        !vr_crypto_sha256((const unsigned char *)*canonical_json,
                          canonical_length, digest) ||
        !hex_encode(digest, sizeof(digest), request_hash, 65U)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to hash remote YouTube request");
        goto done;
    }
    succeeded = true;
    vr_error_clear(error);
done:
    vr_crypto_clear(digest, sizeof(digest));
    vr_json_document_free(document);
    vr_json_document_free(normalized);
    vr_json_document_free(canonical_document);
    free(normalized_json);
    if (!succeeded) {
        if(error&&error->code==VR_ERROR_INVALID_ARGUMENT&&
           strncmp(error->message,"invalid input: ",15U)!=0){
            char detail[sizeof(error->message)];
            memcpy(detail,error->message,sizeof(detail));
            detail[sizeof(detail)-1U]=0;
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid input: %s",detail);
        }
        free(*url); *url = NULL;
        free(*license); *license = NULL;
        free(*proof); *proof = NULL;
        free(*canonical_json); *canonical_json = NULL;
    }
    return succeeded;
}

static bool valid_replay(const char *raw, vr_error *error) {
    vr_json_document *document = NULL;
    bool valid;
    if (raw == NULL || !vr_json_parse(raw, strlen(raw), 64U * 1024U,
                                      &document, error)) return false;
    valid = vr_json_root_is_object(document) && vr_json_object_has(document, "task_id");
    vr_json_document_free(document);
    return valid;
}

static vr_remote_reserve_result replay_row(vr_db_result *result,
                                           const char *request_hash,
                                           char **response, size_t *response_length,
                                           vr_error *error) {
    char *old_hash = NULL;
    char *state = NULL;
    char *stored_response = NULL;
    vr_remote_reserve_result outcome = VR_REMOTE_RESERVE_ERROR;
    if (!copy_db_text(result, 0U, 0U, &old_hash, error) ||
        !copy_db_text(result, 0U, 1U, &state, error) ||
        !copy_db_text(result, 0U, 2U, &stored_response, error)) goto done;
    if (old_hash == NULL || strlen(old_hash) != strlen(request_hash) ||
        !vr_crypto_constant_time_equal((const unsigned char *)old_hash,
                                       (const unsigned char *)request_hash,
                                       strlen(request_hash))) {
        outcome = VR_REMOTE_RESERVE_CONFLICT;
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "conflict: Idempotency-Key was already used with a different payload");
        goto done;
    }
    if (state != NULL && strcmp(state, "failed") == 0) {
        outcome = VR_REMOTE_RESERVE_CONFLICT;
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "conflict: remote request previously failed; use a new Idempotency-Key to retry");
        goto done;
    }
    if (state == NULL || strcmp(state, "completed") != 0) {
        outcome = VR_REMOTE_RESERVE_CONFLICT;
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "conflict: remote request is already being processed");
        goto done;
    }
    if (!valid_replay(stored_response, error)) {
        outcome = VR_REMOTE_RESERVE_ERROR;
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "remote request result is invalid");
        goto done;
    }
    *response = stored_response;
    *response_length = strlen(stored_response);
    stored_response = NULL;
    outcome = VR_REMOTE_RESERVE_REPLAY;
    vr_error_clear(error);
done:
    free(old_hash);
    free(state);
    free(stored_response);
    return outcome;
}

static vr_remote_reserve_result reserve_request(vr_db_pool *database,
                                                const char *token_hash,
                                                const char *idempotency_key,
                                                const char *request_hash,
                                                char **replay_response,
                                                size_t *replay_length,
                                                vr_error *error) {
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))";
    static const char existing_sql[] =
        "SELECT request_hash,status,CASE WHEN octet_length(response_json::text)<=65536 "
        "THEN response_json::text END FROM remote_api_requests "
        "WHERE token_hash=$1 AND idempotency_key=$2 FOR UPDATE";
    static const char count_recent_sql[] =
        "SELECT count(*) FROM remote_api_requests "
        "WHERE token_hash=$1 AND created_at>now()-interval '1 minute'";
    static const char count_pending_sql[] =
        "SELECT count(*) FROM remote_api_requests "
        "WHERE token_hash=$1 AND status='pending' AND lease_until>now()";
    static const char insert_sql[] =
        "INSERT INTO remote_api_requests "
        "(id,token_hash,idempotency_key,request_hash,request_json,status,lease_owner,lease_until) "
        "VALUES($1::uuid,$2,$3,$4,'{}'::jsonb,'pending','remote-api:c',now()+interval '24 hours') "
        "ON CONFLICT(token_hash,idempotency_key) DO NOTHING";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char lock_key[384];
    char quota_key[128];
    char request_uuid[37];
    char request_compact[33];
    const char *parameters[4];
    long long recent = 0LL;
    long long pending = 0LL;
    const char *count_text;
    size_t count_length = 0U;
    unsigned long inserted = 0UL;
    vr_remote_reserve_result outcome = VR_REMOTE_RESERVE_ERROR;
    int length;
    *replay_response = NULL;
    *replay_length = 0U;
    length = snprintf(lock_key, sizeof(lock_key), "remote-api:%s:%s",
                      token_hash, idempotency_key);
    if (length < 0 || (size_t)length >= sizeof(lock_key)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Idempotency-Key is too long");
        return VR_REMOTE_RESERVE_ERROR;
    }
    length = snprintf(quota_key, sizeof(quota_key), "remote-api-quota:%s", token_hash);
    if (length < 0 || (size_t)length >= sizeof(quota_key) ||
        !random_uuid(request_uuid, request_compact, error)) return VR_REMOTE_RESERVE_ERROR;
    (void)request_compact;
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    parameters[0] = lock_key;
    if (!execute_tx(transaction, advisory_sql, 1, parameters, error)) goto done;
    parameters[0] = quota_key;
    if (!execute_tx(transaction, advisory_sql, 1, parameters, error)) goto done;
    parameters[0] = token_hash;
    parameters[1] = idempotency_key;
    if (!tx_query(transaction, existing_sql, 2, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 0U) {
        outcome = replay_row(result, request_hash, replay_response, replay_length, error);
        vr_db_result_free(result);
        result = NULL;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = token_hash;
    if (!tx_query(transaction, count_recent_sql, 1, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        (count_text = vr_db_result_value(result, 0U, 0U, &count_length)) == NULL) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "remote quota query returned invalid state");
        goto done;
    }
    {
        char count_copy[32];
        char *end = NULL;
        if (count_length == 0U || count_length >= sizeof(count_copy)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "remote quota count exceeds its limit");
            goto done;
        }
        memcpy(count_copy, count_text, count_length);
        count_copy[count_length] = '\0';
        recent = strtoll(count_copy, &end, 10);
        if (end == count_copy || *end != '\0' || recent < 0LL) {
            vr_error_set(error, VR_ERROR_INTERNAL, "remote quota count is invalid");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!tx_query(transaction, count_pending_sql, 1, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        (count_text = vr_db_result_value(result, 0U, 0U, &count_length)) == NULL) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "remote pending count returned invalid state");
        goto done;
    }
    {
        char count_copy[32];
        char *end = NULL;
        if (count_length == 0U || count_length >= sizeof(count_copy)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "remote pending count exceeds its limit");
            goto done;
        }
        memcpy(count_copy, count_text, count_length);
        count_copy[count_length] = '\0';
        pending = strtoll(count_copy, &end, 10);
        if (end == count_copy || *end != '\0' || pending < 0LL) {
            vr_error_set(error, VR_ERROR_INTERNAL, "remote pending count is invalid");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (recent >= VR_REMOTE_MAX_PER_MINUTE || pending >= VR_REMOTE_MAX_ACTIVE) {
        outcome = VR_REMOTE_RESERVE_RATE_LIMITED;
        vr_error_set(error, VR_ERROR_LOCK_BUSY, "too many login attempts");
        goto done;
    }
    parameters[0] = request_uuid;
    parameters[1] = token_hash;
    parameters[2] = idempotency_key;
    parameters[3] = request_hash;
    if (!tx_query(transaction, insert_sql, 4, parameters, &result, error) ||
        !vr_db_result_affected_rows(result, &inserted)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "remote request reservation failed");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (inserted == 0UL) {
        parameters[0] = token_hash;
        parameters[1] = idempotency_key;
        if (!tx_query(transaction, existing_sql, 2, parameters, &result, error)) goto done;
        outcome = vr_db_result_rows(result) == 0U
            ? VR_REMOTE_RESERVE_ERROR
            : replay_row(result, request_hash, replay_response, replay_length, error);
        if (outcome == VR_REMOTE_RESERVE_ERROR && error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "remote request reservation race could not be resolved");
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    outcome = VR_REMOTE_RESERVE_NEW;
    vr_error_clear(error);
done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_crypto_clear(request_compact, sizeof(request_compact));
    vr_crypto_clear(lock_key, sizeof(lock_key));
    vr_crypto_clear(quota_key, sizeof(quota_key));
    return outcome;
}

#define V2_IMPORT_CONFIG_CAP 262144U
#define V2_IMPORT_URL_CAP 8192U
struct vr_v2_auto_youtube_owner {
    vr_db_pool *db;
    /* Future exact Rust typed request issuer must establish normalized Value,
     * UUID-independent URL parser equivalence and auth/currentness. */
    char url[V2_IMPORT_URL_CAP+1U],license[129];
    size_t url_length,license_length;
    bool has_license,has_priority,has_configuration;
    int32_t priority;
    char configuration[V2_IMPORT_CONFIG_CAP+1U];
    size_t configuration_length;
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted,acknowledged,cancel_bound,attempt_bound;
    const atomic_bool *cancel_identity;
    /* Immutable generated identities retained even when no rollback/commit
     * acknowledgment is available; never substitute a dedupe winner. */
    char attempted_task[37],attempted_workflow[37],attempted_video[12];
    char attempted_run[33],attempted_ingest[33],attempted_job[33],attempted_event[33];
    char acknowledged_task[37],acknowledged_workflow[37];
    bool acknowledged_duplicate;
};
static bool import_authority(const vr_v2_auto_youtube_owner *o){(void)o;return false;}
static bool import_current(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel){
    return import_authority(o)&&o&&o->db==db&&cancel&&!atomic_load(&o->tainted)&&!atomic_load(cancel)&&
        (!atomic_load(&o->consumed)||(atomic_load(&o->cancel_bound)&&o->cancel_identity==cancel));
}
static bool import_atom(const char *s,size_t n,const char *alphabet){
    for(size_t i=0;i<n;i++)if(!s[i]||!strchr(alphabet,s[i]))return false;
    return true;
}
static bool import_uuid(const char s[37]){
    if(s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool import_bind_attempt(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    const char task[37],const char workflow[37],const char video[12],const char run[33],
    const char ingest[33],const char job[33],const char event[33]){
    if(!import_current(o,db,cancel)||atomic_load(&o->attempt_bound)||atomic_load(&o->acknowledged)||
       !import_uuid(task)||!import_uuid(workflow)||video[11]||
       !import_atom(video,11,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")||
       run[32]||ingest[32]||job[32]||event[32]||
       !import_atom(run,32,"0123456789abcdef")||!import_atom(ingest,32,"0123456789abcdef")||
       !import_atom(job,32,"0123456789abcdef")||!import_atom(event,32,"0123456789abcdef"))return false;
    /* Only the request owner that won consumed CAS writes these fields.
     * Publish once after all exact IDs (and prior cancel binding) are stored. */
    memcpy(o->attempted_task,task,37U);memcpy(o->attempted_workflow,workflow,37U);
    memcpy(o->attempted_video,video,12U);memcpy(o->attempted_run,run,33U);
    memcpy(o->attempted_ingest,ingest,33U);memcpy(o->attempted_job,job,33U);
    memcpy(o->attempted_event,event,33U);atomic_store(&o->attempt_bound,true);
    return import_current(o,db,cancel);
}
static bool import_name(const char s[64]){
    const char *end=memchr(s,0,64);
    return end&&end-s>8&&!memcmp(s,"vr_b238_",8)&&
        import_atom(s,(size_t)(end-s),"abcdefghijklmnopqrstuvwxyz0123456789_");
}
static bool import_system(const char s[21]){
    const char *end=memchr(s,0,21);
    return end&&end!=s&&import_atom(s,(size_t)(end-s),"0123456789");
}
static bool import_fence(vr_db_transaction *tx,vr_v2_auto_youtube_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_error *e){
    if(!import_current(o,db,cancel))return false;
    if(!execute_tx(tx,"SELECT pg_stat_clear_snapshot()",0,NULL,e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_auto_youtube.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=tx_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&
        vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==1&&vr_db_result_columns(r)==1;
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");vr_db_result_free(r);return ok;
}
/* Native positive effect proof; old callers use their original execute
 * semantics exactly. Native zero/suppressed/ambiguous required changes hold. */
static bool import_change(vr_db_transaction *tx,vr_v2_auto_youtube_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,bool *attempted,const char *sql,int count,const char *const params[],vr_error *e){
    if(!o)return execute_tx(tx,sql,count,params,e);
    if(!atomic_load(&o->attempt_bound)||!import_fence(tx,o,db,cancel,e))return false;
    *attempted=true;
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=tx_query(tx,sql,count,params,&r,e)&&vr_db_result_affected_rows(r,&changed)&&changed==1UL;
    vr_db_result_free(r);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native import write not positively confirmed");
    return ok;
}
static bool create_auto_youtube(vr_db_pool *database, const char *video_id,
                                const char *license, const char *proof, bool remote_readback,
                                vr_v2_auto_youtube_owner *native,const atomic_bool *cancel,bool *attempted,
                                vr_remote_dispatch *dispatch, vr_error *error) {
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))";
    static const char duplicate_sql[] =
        "SELECT task_id::text FROM ingested_videos WHERE platform='youtube' AND source_id=$1";
    static const char task_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count) "
        "VALUES($1::uuid,'youtube'::source_type,$2,$3::source_license,'created'::task_status,0,'auto_youtube',$4,0,'auto_youtube',$5,0)";
    static const char native_task_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count)"
        " VALUES($1::uuid,'youtube'::source_type,$2,$3::source_license,'created'::task_status,$4::integer,$5,$6,0,$7,NULL,0)";
    static const char ingest_sql[] =
        "INSERT INTO ingested_videos(id,platform,source_id,task_id,published_at) "
        "VALUES($1::uuid,'youtube',$2,$3::uuid,NULL) ON CONFLICT(platform,source_id) DO NOTHING";
    static const char owner_sql[] =
        "UPDATE tasks SET runtime_owner='rust',runtime_origin='youtube_auto' WHERE id=$1::uuid";
    static const char workflow_sql[] =
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
        "VALUES($1::uuid,$2::uuid,1,'running','download',$3::jsonb)";
    static const char inbox_sql[] =
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine) "
        "VALUES($1::uuid,$2::uuid,$3::uuid,'download',1,$4,'{}'::jsonb,4,'rust-v2') "
        "ON CONFLICT(operation_key) DO NOTHING";
    static const char remote_inbox_sql[] =
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine) "
        "VALUES($1::uuid,$2::uuid,$3::uuid,'download',1,$4,'{}'::jsonb,$5::integer,'rust-v2') "
        "ON CONFLICT(operation_key) DO NOTHING";
    static const char event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
        "VALUES($1::uuid,$2::uuid,NULL,'workflow.started',$3::jsonb)";
    static const char legacy_configuration[] = "{\"legacy_auto_runtime_profile\":true}";
    const char *configuration=native?(native->has_configuration?native->configuration:"null"):legacy_configuration;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char task_compact[33];
    char workflow_compact[33];
    char run_compact[33];
    char ingest_compact[33];
    char job_compact[33];
    char event_compact[33];
    char unused_uuid[37];
    char task_url[96];
    char advisory_key[64];
    char operation_key[128];
    char event_details[96];
    const char *parameters[5];
    unsigned long inserted = 0UL;
    bool success = false;
    memset(dispatch, 0, sizeof(*dispatch));
    if(native&&!import_current(native,database,cancel))goto done;
    if (!random_uuid(dispatch->task_id, task_compact, error) ||
        !random_uuid(dispatch->workflow_id, workflow_compact, error) ||
        !random_uuid(unused_uuid, run_compact, error) ||
        !random_uuid(unused_uuid, ingest_compact, error) ||
        !random_uuid(unused_uuid, job_compact, error) ||
        !random_uuid(unused_uuid, event_compact, error)) goto done;
    (void)snprintf(task_url, sizeof(task_url),
                   "https://www.youtube.com/watch?v=%s", video_id);
    (void)snprintf(advisory_key, sizeof(advisory_key), "youtube:%s", video_id);
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if(native&&(!execute_tx(transaction,"SET LOCAL statement_timeout='3s'",0,NULL,error)||
        !execute_tx(transaction,"SET LOCAL lock_timeout='250ms'",0,NULL,error)||
        !import_fence(transaction,native,database,cancel,error)))goto done;
    parameters[0] = advisory_key;
    if (!execute_tx(transaction, advisory_sql, 1, parameters, error)) goto done;
    parameters[0] = video_id;
    if (!tx_query(transaction, duplicate_sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 0U) {
        if(native&&vr_db_result_rows(result)!=1U)goto done;
        char *winner = NULL;
        if (!copy_db_text(result, 0U, 0U, &winner, error) || winner == NULL ||
            strlen(winner) != 36U) {
            free(winner);
            if (error != NULL && error->code == VR_ERROR_NONE)
                vr_error_set(error, VR_ERROR_INTERNAL, "YouTube dedupe returned an invalid task id");
            goto done;
        }
        (void)snprintf(dispatch->task_id, sizeof(dispatch->task_id), "%s", winner);
        free(winner);
        vr_db_result_free(result);
        result = NULL;
        if(native&&!import_fence(transaction,native,database,cancel,error))goto done;
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        if(native)memset(dispatch->workflow_id,0,sizeof(dispatch->workflow_id));
        else dispatch->workflow_id[0] = '\0';
        dispatch->deduped = true;
        success = true;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = dispatch->task_id;
    parameters[1] = task_url;
    parameters[2] = license;
    parameters[3] = run_compact;
    parameters[4] = proof;
    if(native){
        if(!import_fence(transaction,native,database,cancel,error)||
           !tx_query(transaction,"SELECT COALESCE(($1::jsonb)->'origin'='\"youtube_home_scan\"'::jsonb,false)",
              1,(const char *const[]){configuration},&result,error))goto done;
        const char *home_value=vr_db_result_rows(result)==1?vr_db_result_value(result,0,0,NULL):NULL;
        if(!home_value||(strcmp(home_value,"t")&&strcmp(home_value,"f")))goto done;
        bool home=!strcmp(home_value,"t");vr_db_result_free(result);result=NULL;
        int32_t priority=native->has_priority?native->priority:0;
        priority=priority<-100?-100:priority>100?100:priority;
        char priority_text[16],created_by[96];
        (void)snprintf(priority_text,sizeof(priority_text),"%d",(int)priority);
        const char *origin=home?"youtube_home_scan":"auto_youtube";
        if(home)(void)snprintf(created_by,sizeof(created_by),"youtube_home_scan;auto_publish=;run_id=%s",run_compact);
        else (void)snprintf(created_by,sizeof(created_by),"auto_youtube");
        if(!import_bind_attempt(native,database,cancel,dispatch->task_id,dispatch->workflow_id,
            video_id,run_compact,ingest_compact,job_compact,event_compact))goto done;
        if(!import_change(transaction,native,database,cancel,attempted,native_task_sql,7,
            (const char *const[]){dispatch->task_id,task_url,license,priority_text,origin,run_compact,created_by},error))goto done;
    }else{
        if (!tx_query(transaction, task_sql, 5, parameters, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
    parameters[0] = ingest_compact;
    parameters[1] = video_id;
    parameters[2] = dispatch->task_id;
    if(native){
        if(!atomic_load(&native->attempt_bound)||!import_fence(transaction,native,database,cancel,error))goto done;
        *attempted=true;
    }
    if (!tx_query(transaction, ingest_sql, 3, parameters, &result, error) ||
        !vr_db_result_affected_rows(result, &inserted)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (inserted != 1UL) {
        if(native){
            /* Original Rust awaits positive rollback before reading winner.
             * The C void rollback is not sufficient to claim native dedupe. */
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"native import uniqueness race rollback unconfirmed");
            goto done;
        }
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        if (!vr_db_query_params(database, duplicate_sql, 1,
                                (const char *const[]){video_id}, &result, error)) goto done;
        if (vr_db_result_rows(result) != 1U) {
            /* The advisory-lock owner should have made the winner visible. */
            vr_db_result_free(result);
            result = NULL;
            if (error != NULL && error->code == VR_ERROR_NONE)
                vr_error_set(error, VR_ERROR_INTERNAL, "YouTube dedupe winner could not be loaded");
            goto done;
        }
        {
            size_t winner_length = 0U;
            const char *winner = vr_db_result_value(result, 0U, 0U, &winner_length);
            if (winner == NULL || winner_length != 36U) {
                vr_db_result_free(result);
                result = NULL;
                vr_error_set(error, VR_ERROR_INTERNAL, "YouTube dedupe returned an invalid task id");
                goto done;
            }
            memcpy(dispatch->task_id, winner, 36U);
            dispatch->task_id[36] = '\0';
        }
        vr_db_result_free(result);
        result = NULL;
        dispatch->workflow_id[0] = '\0';
        dispatch->deduped = true;
        success = true;
        goto done;
    }
    parameters[0] = dispatch->task_id;
    if (!import_change(transaction,native,database,cancel,attempted,owner_sql,1,parameters,error)) goto done;
    parameters[0] = dispatch->workflow_id;
    parameters[1] = dispatch->task_id;
    parameters[2] = configuration;
    if (!import_change(transaction,native,database,cancel,attempted,workflow_sql,3,parameters,error)) goto done;
    const char *download_attempts = "4";
    if (remote_readback) {
        /* Rust insert_job reads this scalar from the inserted workflow even
         * when its INSERT was suppressed or changed by a DB trigger. A
         * missing row is a precommit database error, not a committed flow. */
        if(native&&!import_fence(transaction,native,database,cancel,error))goto done;
        if (!tx_query(transaction,
            "SELECT COALESCE(configuration->'manual_download_only'='true'::jsonb,false)"
            " AND NOT COALESCE(configuration->'manual_download_enqueued'='true'::jsonb,false)"
            " FROM vr2_workflows WHERE id=$1::uuid",1,
            (const char *const[]){dispatch->workflow_id},&result,error)) goto done;
        const char *manual=vr_db_result_rows(result)==1U?vr_db_result_value(result,0U,0U,NULL):NULL;
        if (!manual ||
            (strcmp(manual,"t") && strcmp(manual,"f"))) {
            vr_error_set(error,VR_ERROR_INTERNAL,"remote workflow admission readback failed");goto done;
        }
        if (!strcmp(manual,"t")) download_attempts="1";
        vr_db_result_free(result);result=NULL;
    }
    (void)snprintf(operation_key, sizeof(operation_key),
                   "vr2:%s:download:1", dispatch->workflow_id);
    parameters[0] = job_compact;
    parameters[1] = dispatch->workflow_id;
    parameters[2] = dispatch->task_id;
    parameters[3] = operation_key;
    if (remote_readback) {
        parameters[4]=download_attempts;
        if (!import_change(transaction,native,database,cancel,attempted,remote_inbox_sql,5,parameters,error)) goto done;
    } else if (!execute_tx(transaction, inbox_sql, 4, parameters, error)) goto done;
    (void)snprintf(event_details, sizeof(event_details),
                   "{\"generation\":1,\"video_id\":\"%s\"}", video_id);
    parameters[0] = event_compact;
    parameters[1] = dispatch->workflow_id;
    parameters[2] = event_details;
    if (!import_change(transaction,native,database,cancel,attempted,event_sql,3,parameters,error)) goto done;
    if(native&&!import_fence(transaction,native,database,cancel,error))goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    success = true;
    vr_error_clear(error);
done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_crypto_clear(task_compact, sizeof(task_compact));
    vr_crypto_clear(workflow_compact, sizeof(workflow_compact));
    vr_crypto_clear(run_compact, sizeof(run_compact));
    vr_crypto_clear(ingest_compact, sizeof(ingest_compact));
    vr_crypto_clear(job_compact, sizeof(job_compact));
    vr_crypto_clear(event_compact, sizeof(event_compact));
    vr_crypto_clear(unused_uuid, sizeof(unused_uuid));
    return success;
}

bool vr_v2_import_admit(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    vr_v2_import_result *out,vr_error *e){
    if(!import_authority(o)){if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native YouTube import not qualified");return false;}
    if(!o||!db||db!=o->db||!e||!out||out->state!=VR_V2_IMPORT_HELD||out->status||
       out->task_id[0]||out->workflow_id[0]||out->deduped||out->body||out->length||
       !import_current(o,db,cancel)||atomic_load(&o->acknowledged)||
       atomic_load(&o->cancel_bound)||atomic_load(&o->attempt_bound)||
       !import_name(o->database)||!import_name(o->role)||!import_system(o->system_id)||
       o->marker[64]||!import_atom(o->marker,64,"0123456789abcdef")||
       !o->url_length||o->url_length>V2_IMPORT_URL_CAP||
       o->url[o->url_length]||memchr(o->url,0,o->url_length)||
       (o->has_license&&(o->license_length>=sizeof(o->license)||o->license[o->license_length]||
          memchr(o->license,0,o->license_length)))||(!o->has_license&&o->license_length)||
       (!o->has_configuration&&o->configuration_length)||
       (o->has_configuration&&(!o->configuration_length||o->configuration_length>V2_IMPORT_CONFIG_CAP||
          o->configuration[o->configuration_length]||memchr(o->configuration,0,o->configuration_length)))){
        if(e)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid native YouTube import owner");
        return false;
    }
    bool expected=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&expected,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"native YouTube import already consumed");return false;
    }
    o->cancel_identity=cancel;atomic_store(&o->cancel_bound,true);
    vr_error_clear(e);
    const char *configuration=o->has_configuration?o->configuration:"null";
    vr_json_document *doc=NULL;
    if(!vr_json_parse(configuration,o->has_configuration?o->configuration_length:4U,
        V2_IMPORT_CONFIG_CAP,&doc,e))return false;
    vr_json_document_free(doc);
    /* Pure URL parser only: no fetch, DNS, media or provider. Original
     * validate_youtube_url/youtube_video_id equivalence must be attested
     * by the future normalized request issuer (CURLU differences held). */
    char video_id[12]={0};
    if(!vr_youtube_video_id_from_url(o->url,video_id,e)){
        if(e->code==VR_ERROR_INVALID_ARGUMENT&&import_current(o,db,cancel)){
            out->state=VR_V2_IMPORT_REJECTED;out->status=400;return true;
        }
        return false;
    }
    const char *license=o->has_license?o->license:"unknown";
    if(strcmp(license,"own")&&strcmp(license,"authorized")&&strcmp(license,"cc")&&strcmp(license,"unknown")){
        if(!import_current(o,db,cancel))return false;
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"unsupported source license");
        out->state=VR_V2_IMPORT_REJECTED;out->status=400;return true;
    }
    vr_remote_dispatch dispatch={0};bool attempted=false;
    if(!create_auto_youtube(db,video_id,license,NULL,true,o,cancel,&attempted,&dispatch,e)){
        if(attempted)out->state=VR_V2_IMPORT_UNKNOWN;
        atomic_store(&o->tainted,true);
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native YouTube import held");
        return false;
    }
    /* For native mode the shared core succeeds only after positive COMMIT,
     * not after its legacy unconfirmed-rollback winner branch. */
    out->state=VR_V2_IMPORT_ACK_HELD;
    if(!import_uuid(dispatch.task_id)||
       (dispatch.deduped?(dispatch.workflow_id[0]!=0||atomic_load(&o->attempt_bound)):
        (!import_uuid(dispatch.workflow_id)||!atomic_load(&o->attempt_bound)||
         memcmp(dispatch.task_id,o->attempted_task,37U)||memcmp(dispatch.workflow_id,o->attempted_workflow,37U)))){
        atomic_store(&o->tainted,true);return false;
    }
    memcpy(o->acknowledged_task,dispatch.task_id,37U);
    memcpy(o->acknowledged_workflow,dispatch.workflow_id,37U);
    o->acknowledged_duplicate=dispatch.deduped;atomic_store(&o->acknowledged,true);
    memcpy(out->task_id,dispatch.task_id,37U);memcpy(out->workflow_id,dispatch.workflow_id,37U);
    out->deduped=dispatch.deduped;
    return import_current(o,db,cancel);
}
bool vr_v2_import_read_permitted(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    const vr_v2_import_result *out){
    return import_current(o,db,cancel)&&atomic_load(&o->consumed)&&atomic_load(&o->acknowledged)&&out&&
        out->state==VR_V2_IMPORT_ACK_HELD&&!out->status&&!out->body&&!out->length&&
        !memcmp(out->task_id,o->acknowledged_task,37U)&&!memcmp(out->workflow_id,o->acknowledged_workflow,37U)&&
        out->deduped==o->acknowledged_duplicate;
}
bool vr_v2_import_read_fence(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    const vr_v2_import_result *out,vr_db_transaction *tx,vr_error *e){
    return vr_v2_import_read_permitted(o,db,cancel,out)&&import_fence(tx,o,db,cancel,e);
}

typedef enum {
    VR_REMOTE_RECEIPT_OK,
    VR_REMOTE_RECEIPT_FAILED,
    VR_REMOTE_RECEIPT_HELD
} vr_remote_receipt_outcome;

/* Original scheduler returns Database::task then (only new intake)
 * Scheduler::workflow, after COMMIT. Only their IDs enter the public answer,
 * but the full typed row must decode first. Project the validation in PG to
 * avoid transferring arbitrary historical text/configuration. No ownership
 * or current state predicate: remote dedupe may select a historical V1 Task.
 * Do not treat a valid but unqualified representation as a failed decode;
 * retain the authoritative pending reservation instead (no automatic retry).
 */
static vr_remote_receipt_outcome remote_receipt_row(vr_db_pool *database,
        const char *id,bool workflow,vr_error *error) {
    static const char task_sql[] =
        "SELECT CASE WHEN id IS NULL OR source_type IS NULL OR status IS NULL OR priority IS NULL OR created_at IS NULL OR updated_at IS NULL THEN 'invalid'"
        " WHEN current_setting('server_encoding')<>'UTF8' OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
        " OR EXTRACT(YEAR FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999"
        " OR EXTRACT(YEAR FROM updated_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 'held'"
        " WHEN COALESCE(octet_length(source_url),0)::bigint+COALESCE(octet_length(error_code),0)::bigint"
        " +COALESCE(octet_length(error_message),0)::bigint+octet_length(source_type::text)::bigint"
        " +octet_length(upper(status::text))::bigint>2097152 THEN 'held' ELSE 'ok' END"
        " FROM tasks WHERE id=$1::uuid";
    static const char workflow_sql[] =
        "SELECT CASE WHEN id IS NULL OR task_id IS NULL OR generation IS NULL OR state IS NULL OR current_stage IS NULL"
        " OR configuration IS NULL OR created_at IS NULL OR updated_at IS NULL THEN 'invalid'"
        " WHEN current_setting('server_encoding')<>'UTF8' OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
        " OR EXTRACT(YEAR FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999"
        " OR EXTRACT(YEAR FROM updated_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 'held'"
        " WHEN octet_length(configuration::text)>2097152 OR octet_length(state)::bigint"
        " +octet_length(current_stage)::bigint+COALESCE(octet_length(last_error),0)::bigint>2097152 THEN 'held'"
        " WHEN jsonb_path_exists(configuration,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') THEN 'held'"
        " WHEN jsonb_path_exists(configuration,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid'"
        " WHEN jsonb_path_exists(configuration,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'held'"
        " ELSE 'ok' END FROM vr2_workflows WHERE id=$1::uuid";
    vr_db_result *row=NULL;
    vr_remote_receipt_outcome outcome=VR_REMOTE_RECEIPT_FAILED;
    if (!vr_db_query_params(database,workflow?workflow_sql:task_sql,1,
                           (const char *const[]){id},&row,error)) goto done;
    if (vr_db_result_rows(row)==0U) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"resource not found: %s %s",workflow?"workflow":"task",id);
        goto done;
    }
    const char *state=vr_db_result_rows(row)==1U?vr_db_result_value(row,0U,0U,NULL):NULL;
    if (!state || !strcmp(state,"invalid")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"remote scheduler committed receipt cannot decode");goto done;
    }
    if (!strcmp(state,"held")) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"remote scheduler committed receipt outside decode proof");
        outcome=VR_REMOTE_RECEIPT_HELD;goto done;
    }
    if (strcmp(state,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"remote scheduler committed receipt projection invalid");goto done;
    }
    vr_error_clear(error);outcome=VR_REMOTE_RECEIPT_OK;
done:
    vr_db_result_free(row);return outcome;
}

static vr_remote_receipt_outcome remote_receipt_readback(vr_db_pool *database,
        const vr_remote_dispatch *dispatch,vr_error *error) {
    vr_remote_receipt_outcome outcome=remote_receipt_row(database,dispatch->task_id,false,error);
    if (outcome!=VR_REMOTE_RECEIPT_OK || dispatch->deduped) return outcome;
    return remote_receipt_row(database,dispatch->workflow_id,true,error);
}

static bool make_response(const vr_remote_dispatch *dispatch, const char *source_id,
                          char **output, size_t *output_length, vr_error *error) {
    vr_json_document *document = NULL;
    bool succeeded = false;
    *output = NULL;
    *output_length = 0U;
    if (!vr_json_parse("{}", 2U, 2U, &document, error) ||
        !vr_json_object_set_string(document, "task_id", dispatch->task_id,
                                   strlen(dispatch->task_id), error)) goto done;
    if (dispatch->deduped) {
        if (!vr_json_object_set_null(document, "pipeline_job_id", error)) goto done;
    } else if (!vr_json_object_set_string(document, "pipeline_job_id",
                                          dispatch->workflow_id,
                                          strlen(dispatch->workflow_id), error)) goto done;
    if (!vr_json_object_set_bool(document, "deduped", dispatch->deduped, error) ||
        !vr_json_object_set_string(document, "source_id", source_id,
                                   strlen(source_id), error) ||
        !vr_json_write(document, output, output_length, error)) goto done;
    succeeded = true;
done:
    vr_json_document_free(document);
    if (!succeeded) {
        free(*output);
        *output = NULL;
        *output_length = 0U;
    }
    return succeeded;
}

/* V1 intake has no remote Bearer/idempotency side effects. Reuse only the
 * durable enqueue transaction and response builder; its serde shape differs
 * from the remote API's request normalization/hash policy. */
int vr_auto_youtube_post(vr_db_pool *database,const char *body,size_t body_length,
                         char **response,size_t *response_length,vr_error *error) {
    static const char *const keys[]={"url","license","proof_url","auto_publish"};
    vr_json_document *doc=NULL;
    vr_db_result *row=NULL;
    vr_remote_dispatch dispatch;
    const char *url=NULL,*license="authorized",*proof_text=NULL;
    size_t url_length=0,license_length=10U,proof_length=0;
    char *url_copy=NULL,*proof=NULL;
    char video_id[12],license_copy[11];
    bool ignored=false;
    int status=500;
    if (!database || !response || !response_length || !error) return 500;
    if (!body) body="";
    *response=NULL;*response_length=0;
    vr_error_clear(error);
    if (!vr_json_parse(body,body_length,2U*1024U*1024U,&doc,error)) {
        status=400;goto done;
    }
    if (!vr_json_root_is_object(doc)) goto shape;
    for (size_t i=0;i<sizeof(keys)/sizeof(keys[0]);++i)
        if (vr_json_object_key_count(doc,keys[i])>1U) goto shape;
    if (!vr_json_object_string(doc,"url",&url,&url_length) ||
        (vr_json_object_has(doc,"license") &&
         !vr_json_object_string(doc,"license",&license,&license_length)) ||
        (vr_json_object_has(doc,"proof_url") && !vr_json_object_is_null(doc,"proof_url") &&
         !vr_json_object_string(doc,"proof_url",&proof_text,&proof_length)) ||
        (vr_json_object_has(doc,"auto_publish") && !vr_json_object_is_null(doc,"auto_publish") &&
         !vr_json_object_bool(doc,"auto_publish",&ignored))) goto shape;
    if (!((license_length==3U && memcmp(license,"own",3U)==0) ||
          (license_length==10U && memcmp(license,"authorized",10U)==0) ||
          (license_length==2U && memcmp(license,"cc",2U)==0) ||
          (license_length==7U && memcmp(license,"unknown",7U)==0))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid YouTube license");status=400;goto done;
    }
    if (!proof_url(proof_text,proof_length,&proof,true,error)) {
        status=error_status(error);goto done;
    }
    if (memchr(url,'\0',url_length)!=NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid URL");status=400;goto done;
    }
    url_copy=malloc(url_length+1U);
    if (!url_copy) {vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy YouTube URL");goto done;}
    memcpy(url_copy,url,url_length);url_copy[url_length]='\0';
    memcpy(license_copy,license,license_length);license_copy[license_length]='\0';
    if (!vr_youtube_video_id_from_url(url_copy,video_id,error)) {
        status=error_status(error);goto done;
    }
    if (!create_auto_youtube(database,video_id,license_copy,proof,false,NULL,NULL,NULL,&dispatch,error)) goto done;
    if (dispatch.deduped) {
        if (!vr_db_query_params(database,
            "SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND"
            " (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))",
            1,(const char *const[]){dispatch.task_id},&row,error)) goto done;
        const char *visible=vr_db_result_value(row,0U,0U,NULL);
        if (!visible) goto done;
        if (strcmp(visible,"t")!=0) {
            vr_error_set(error,VR_ERROR_CONFLICT,"YouTube video belongs to the original V1 workflow");
            status=409;goto done;
        }
    }
    if (!make_response(&dispatch,video_id,response,response_length,error)) goto done;
    status=dispatch.deduped?200:201;
    goto done;
shape:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid auto YouTube request fields");
    status=422;
done:
    vr_db_result_free(row);
    vr_json_document_free(doc);
    free(proof);free(url_copy);
    return status;
}

#define V2_START_CONFIG_CAP 262144U
struct vr_v2_workflow_start_owner {
    vr_db_pool *db;
    /* Exact authenticated StartRequest's canonical UUID and normalized
     * serde Value JSON, from a future independent owner issuer. */
    char task_id[37];
    bool has_configuration;
    char configuration[V2_START_CONFIG_CAP+1U];
    size_t configuration_length;
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted,acknowledged;
    char acknowledged_workflow[37];
};
/* No auth/typed ingress/fixture owner mint exists. No compile switch. */
static bool v2_start_authority(const vr_v2_workflow_start_owner *o){(void)o;return false;}
static bool v2_start_alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool v2_start_uuid(const char s[37]){
    if(s[36])return false;
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep?s[i]!='-':!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool v2_start_name(const char s[64]){
    const char *end=memchr(s,0,64);
    if(!end||end-s<=8||memcmp(s,"vr_b229_",8))return false;
    for(const char *p=s;p<end;p++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*p))return false;
    return true;
}
static bool v2_start_digits(const char *s,size_t cap){
    const char *end=memchr(s,0,cap);if(!end||end==s)return false;
    for(const char *p=s;p<end;p++)if(*p<'0'||*p>'9')return false;
    return true;
}
static bool v2_start_hex64(const char s[65]){
    if(s[64])return false;
    for(size_t i=0;i<64;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
static bool v2_start_current(vr_v2_workflow_start_owner *o,vr_db_pool *db,const atomic_bool *cancel){
    return v2_start_authority(o)&&o&&o->db==db&&!atomic_load(&o->tainted)&&v2_start_alive(cancel);
}
static bool v2_start_fence(vr_db_transaction *tx,vr_v2_workflow_start_owner *o,
    vr_db_pool *db,const atomic_bool *cancel,vr_error *e){
    if(!v2_start_current(o,db,cancel))return false;
    if(!execute_tx(tx,"SELECT pg_stat_clear_snapshot()",0,NULL,e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_workflow_start.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=tx_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&
        vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==1&&vr_db_result_columns(r)==1;
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");vr_db_result_free(r);return ok;
}
/* Preserve existing V1 execute-success semantics. Native owner insists on
 * positive affected-row evidence for required admission writes, and records
 * uncertainty before the first potentially durable effect. */
static bool workflow_start_change(vr_db_transaction *tx,vr_v2_workflow_start_owner *o,
    vr_db_pool *db,const atomic_bool *cancel,bool *attempted,bool exactly_one,
    const char *sql,int count,const char *const params[],vr_error *e){
    if(!o)return execute_tx(tx,sql,count,params,e);
    if(!v2_start_fence(tx,o,db,cancel,e))return false;
    *attempted=true;
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=tx_query(tx,sql,count,params,&r,e)&&vr_db_result_affected_rows(r,&changed)&&
        (exactly_one?changed==1UL:changed<=1UL);
    vr_db_result_free(r);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow start write not positively confirmed");
    return ok;
}

/* One shared Scheduler::start transaction. V1 alone performs its legacy
 * visibility and YouTube source precheck. Native admission never mints a
 * start owner from caller booleans and cannot reach this core unqualified. */
static int workflow_start_core(vr_db_pool *database,const char *task_id,
    vr_v2_workflow_start_owner *native,const char *configuration,const atomic_bool *cancel,
    char workflow[37],bool *attempted,bool *ack,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    char compact[33],run_id[33],unused[37],created_by[96],blockers[1024];
    char task_status[32],generation[16],operation[96],job[37],event[37];
    const char *value=NULL;
    unsigned long changed=0;
    int status=500;
    bool fresh=false,legacy=true;
    if(native&&!v2_start_current(native,database,cancel))goto done;
    if(!vr_db_transaction_begin(database,&tx,error))goto done;
    if(native&&(!execute_tx(tx,"SET LOCAL statement_timeout='3s'",0,NULL,error)||
        !execute_tx(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,error)||
        !v2_start_fence(tx,native,database,cancel,error)))goto done;
    if(!tx_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
                 1,(const char *const[]){task_id},&row,error))goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"V2-managed task not found");status=404;goto done;
    }
    value=vr_db_result_value(row,0,0,NULL);
    if (!value || strlen(value)>=sizeof(task_status)) goto done;
    memcpy(task_status,value,strlen(value)+1U);
    vr_db_result_free(row);row=NULL;
    if (!strcmp(task_status,"CANCELED") || !strcmp(task_status,"PUBLISHED") || !strcmp(task_status,"PUBLISHING")) {
        char message[128];
        (void)snprintf(message,sizeof(message),"task status %s forbids a new workflow",task_status);
        vr_error_set(error,VR_ERROR_CONFLICT,message);status=409;goto done;
    }
    if (!tx_query(tx,
        "SELECT (EXISTS(SELECT 1 FROM operation_inbox i WHERE i.task_id=$1::uuid"
        " AND i.runtime_engine='rust-task-cutover' AND i.status='completed')"
        " AND EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1::uuid))"
        " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
        " (state::text IN ('draft','submitting','submitted','published','unknown')"
        " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
        " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    value=vr_db_result_value(row,0,0,NULL);
    if (!value) goto done;
    if (!strcmp(value,"t")) {
        vr_error_set(error,VR_ERROR_CONFLICT,"historical publication exists; use explicit reconciled publication controls");
        status=409;goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!tx_query(tx,
        "SELECT id::text,state FROM vr2_workflows WHERE task_id=$1::uuid AND state IN ('running','paused','unknown')"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE",1,(const char *const[]){task_id},&row,error)) goto done;
    if (vr_db_result_rows(row)) {
        value=vr_db_result_value(row,0,1,NULL);
        if (!value) goto done;
        if (!strcmp(value,"unknown")) {
            vr_error_set(error,VR_ERROR_CONFLICT,"previous pipeline contains an uncertain publish; reconcile it before restarting");
            status=409;goto done;
        }
        value=vr_db_result_value(row,0,0,NULL);
        if (!value || strlen(value)!=36U) goto done;
        memcpy(workflow,value,37U);
    } else fresh=true;
    vr_db_result_free(row);row=NULL;
    if (fresh) {
        if (!tx_query(tx,"SELECT (COALESCE(MAX(generation),0)+1)::text FROM vr2_workflows WHERE task_id=$1::uuid",
                      1,(const char *const[]){task_id},&row,error)) goto done;
        value=vr_db_result_value(row,0,0,NULL);
        if (!value || strlen(value)>=sizeof(generation)) goto done;
        memcpy(generation,value,strlen(value)+1U);
        vr_db_result_free(row);row=NULL;
        if(native){
            if(!v2_start_fence(tx,native,database,cancel,error)||
               !tx_query(tx,"SELECT COALESCE(($1::jsonb)->'legacy_auto_runtime_profile'='true'::jsonb,false)",
                1,(const char *const[]){configuration},&row,error))goto done;
            value=vr_db_result_value(row,0,0,NULL);
            if(!value||(strcmp(value,"t")&&strcmp(value,"f")))goto done;
            legacy=!strcmp(value,"t");
            vr_db_result_free(row);row=NULL;
        }
        if(legacy){
            if (!vr_task_ownership_blockers(tx,task_id,blockers,sizeof(blockers),error)) goto done;
            if (*blockers) {
                vr_error_set(error,VR_ERROR_CONFLICT,"historical or active work must be settled before automatic restart");
                status=409;goto done;
            }
        }
        if (!random_uuid(workflow,compact,error) || (legacy&&!random_uuid(unused,run_id,error)) ||
            !random_uuid(job,compact,error) || !random_uuid(event,compact,error)) goto done;
        if(legacy){
            (void)snprintf(created_by,sizeof(created_by),"youtube_task_restart;auto_publish=;run_id=%s",run_id);
            if(native){
                if(!v2_start_fence(tx,native,database,cancel,error))goto done;
                *attempted=true;
            }
            if (!tx_query(tx,
                "UPDATE tasks SET runtime_origin='youtube_auto',origin_kind='youtube_task_restart',origin_run_id=$2,created_by=$3"
                " WHERE id=$1::uuid AND source_type::text='youtube' AND source_url IS NOT NULL AND stopped_status IS NULL",
                3,(const char *const[]){task_id,run_id,created_by},&row,error) ||
                !vr_db_result_affected_rows(row,&changed)) goto done;
            if (changed!=1UL) {
                vr_error_set(error,VR_ERROR_CONFLICT,"automatic restart needs an unstopped YouTube source");status=409;goto done;
            }
            vr_db_result_free(row);row=NULL;
        }
        if(native){
            if(!workflow_start_change(tx,native,database,cancel,attempted,true,
                "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
                " VALUES($1::uuid,$2::uuid,$3::integer,'running','download',$4::jsonb)",
                4,(const char *const[]){workflow,task_id,generation,configuration},error))goto done;
        }else if (!execute_tx(tx,
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
            " VALUES($1::uuid,$2::uuid,$3::integer,'running','download','{\"legacy_auto_runtime_profile\":true}'::jsonb)",
            3,(const char *const[]){workflow,task_id,generation},error)) goto done;
        (void)snprintf(operation,sizeof(operation),"vr2:%s:download:%s",workflow,generation);
        if(native){
            /* Scheduler::insert_job's manual-only un-enqueued download gets
             * one attempt; every other ordinary download gets four. */
            if(!workflow_start_change(tx,native,database,cancel,attempted,true,
                "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
                " SELECT $1::uuid,$2::uuid,$3::uuid,'download',$4::integer,$5,'{}'::jsonb,"
                " CASE WHEN COALESCE(configuration->'manual_download_only'='true'::jsonb,false)"
                " AND NOT COALESCE(configuration->'manual_download_enqueued'='true'::jsonb,false) THEN 1 ELSE 4 END,'rust-v2'"
                " FROM vr2_workflows WHERE id=$2::uuid ON CONFLICT(operation_key) DO NOTHING",
                5,(const char *const[]){job,workflow,task_id,generation,operation},error))goto done;
        }else if(!execute_tx(tx,
            "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
            " VALUES($1::uuid,$2::uuid,$3::uuid,'download',$4::integer,$5,'{}'::jsonb,4,'rust-v2')"
            " ON CONFLICT(operation_key) DO NOTHING",
            5,(const char *const[]){job,workflow,task_id,generation,operation},error))goto done;
        if(!workflow_start_change(tx,native,database,cancel,attempted,false,
            "UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,updated_at=now()"
            " WHERE id=$1::uuid AND status='failed'::task_status",
            1,(const char *const[]){task_id},error) ||
           !workflow_start_change(tx,native,database,cancel,attempted,true,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " VALUES($1::uuid,$2::uuid,NULL,'workflow.started',jsonb_build_object('generation',$3::integer))",
            3,(const char *const[]){event,workflow,generation},error))goto done;
    }
    if(native&&!v2_start_fence(tx,native,database,cancel,error))goto done;
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    *ack=true;
    status=200;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

/* Explicit existing-task V1 automatic admission, unchanged prechecks/DTO. */
int vr_auto_youtube_start(vr_db_pool *database,const char *task_id,
                          char **response,size_t *response_length,vr_error *error) {
    vr_db_result *row=NULL;
    vr_json_document *doc=NULL;
    char workflow[37];
    const char *value=NULL;
    int status=500;
    bool attempted=false,ack=false;
    if (!database || !task_id || !response || !response_length || !error) return 500;
    *response=NULL;*response_length=0;
    vr_error_clear(error);
    /* read_task visibility includes historical foreign-owner tasks with a
     * native workflow; scheduler.start still requires Rust ownership. */
    if (!vr_db_query_params(database,
        "SELECT source_type::text FROM tasks t WHERE t.id=$1::uuid"
        " AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");status=404;goto done;
    }
    value=vr_db_result_value(row,0,0,NULL);
    if (!value) goto done;
    if (strcmp(value,"youtube")!=0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"only owned YouTube tasks can be auto-started");status=409;goto done;
    }
    vr_db_result_free(row);row=NULL;
    status=workflow_start_core(database,task_id,NULL,NULL,NULL,workflow,&attempted,&ack,error);
    if(status!=200)goto done;
    status=500;
    if (!vr_json_parse("{}",2U,2U,&doc,error) ||
        !vr_json_object_set_string(doc,"task_id",task_id,strlen(task_id),error) ||
        !vr_json_object_set_string(doc,"pipeline_job_id",workflow,strlen(workflow),error) ||
        !vr_json_write(doc,response,response_length,error)) goto done;
    status=200;
done:
    vr_db_result_free(row);
    vr_json_document_free(doc);
    return status;
}
bool vr_v2_workflow_start_admit(vr_v2_workflow_start_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_workflow_start_result *out,vr_error *e){
    if(!v2_start_authority(o)){if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow start not qualified");return false;}
    if(!o||!db||db!=o->db||!e||!out||out->state!=VR_V2_START_HELD||out->status||
       out->workflow_id[0]||out->body||out->length||!v2_start_current(o,db,cancel)||
       atomic_load(&o->acknowledged)||!v2_start_uuid(o->task_id)||!v2_start_name(o->database)||
       !v2_start_name(o->role)||!v2_start_digits(o->system_id,sizeof(o->system_id))||
       !v2_start_hex64(o->marker)||
       (!o->has_configuration&&o->configuration_length)||
       (o->has_configuration&&(!o->configuration_length||o->configuration_length>V2_START_CONFIG_CAP||
          o->configuration[o->configuration_length]||memchr(o->configuration,0,o->configuration_length)))){
        if(e)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid native workflow start owner");
        return false;
    }
    bool expected=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&expected,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"native workflow start already consumed");return false;
    }
    vr_error_clear(e);
    const char *configuration=o->has_configuration?o->configuration:"null";
    vr_json_document *doc=NULL;
    if(!vr_json_parse(configuration,o->has_configuration?o->configuration_length:4U,
        V2_START_CONFIG_CAP,&doc,e))return false;
    vr_json_document_free(doc);
    bool attempted=false,ack=false;char workflow[37]={0};
    int status=workflow_start_core(db,o->task_id,o,configuration,cancel,workflow,&attempted,&ack,e);
    if(ack){
        if(!v2_start_uuid(workflow)){atomic_store(&o->tainted,true);out->state=VR_V2_START_ACK_HELD;return false;}
        memcpy(o->acknowledged_workflow,workflow,37U);atomic_store(&o->acknowledged,true);
        memcpy(out->workflow_id,workflow,37U);out->state=VR_V2_START_ACK_HELD;
        return v2_start_current(o,db,cancel);
    }
    if(attempted){
        atomic_store(&o->tainted,true);out->state=VR_V2_START_UNKNOWN;
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow start outcome uncertain");
        return false;
    }
    if((status==404||status==409)&&v2_start_current(o,db,cancel)){
        out->state=VR_V2_START_REJECTED;out->status=(unsigned)status;return true;
    }
    atomic_store(&o->tainted,true);
    if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow start held");
    return false;
}
bool vr_v2_workflow_start_read_permitted(vr_v2_workflow_start_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,const char *id){
    return v2_start_current(o,db,cancel)&&atomic_load(&o->consumed)&&atomic_load(&o->acknowledged)&&
        id&&!strcmp(id,o->acknowledged_workflow);
}
bool vr_v2_workflow_start_read_fence(vr_v2_workflow_start_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,const char *id,vr_db_transaction *tx,vr_error *e){
    return vr_v2_workflow_start_read_permitted(o,db,cancel,id)&&v2_start_fence(tx,o,db,cancel,e);
}

static bool settle_request(vr_db_pool *database, const char *token_hash,
                           const char *idempotency_key, const char *response,
                           bool completed, vr_error *error) {
    static const char update_sql[] =
        "UPDATE remote_api_requests SET status=$3,response_json=$4::jsonb,"
        "lease_owner=NULL,completed_at=now(),updated_at=now() "
        "WHERE token_hash=$1 AND idempotency_key=$2 AND status='pending' "
        "AND lease_owner='remote-api:c'";
    const char *parameters[4];
    vr_db_result *result = NULL;
    unsigned long changed = 0UL;
    parameters[0] = token_hash;
    parameters[1] = idempotency_key;
    parameters[2] = completed ? "completed" : "failed";
    parameters[3] = response;
    if (!vr_db_query_params(database, update_sql, 4, parameters, &result, error) ||
        !vr_db_result_affected_rows(result, &changed)) {
        if (result != NULL) vr_db_result_free(result);
        return false;
    }
    vr_db_result_free(result);
    if (changed != 1UL) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "remote request result could not be persisted");
        return false;
    }
    vr_error_clear(error);
    return true;
}

/* Single-owned authorization result. Never stores raw Bearer credentials.
 * The normal wrapper uses a stack ticket; the staged fixture variant is
 * opaque and transfers sole ownership, never enabled by normal CMake. */
struct vr_remote_preflight {
    vr_db_pool *database;
    char token_hash[65];
    char idempotency_key[VR_REMOTE_MAX_KEY + 1U];
};

static int remote_error_status(const vr_error *error) {
    /* The actual quota/auth slot rate limits are handled explicitly. A
     * PostgreSQL lock error is an original Database error, not rate limit. */
    if(error&&error->code==VR_ERROR_LOCK_BUSY)return 500;
    return error && error->code == VR_ERROR_UNAVAILABLE ? 502 : error_status(error);
}

static int preflight_authorize(vr_db_pool *database,const char *authorization_header,
                               const char *idempotency_header,vr_remote_preflight *ticket,
                               vr_error *error) {
    int status = 500;
    memset(ticket,0,sizeof(*ticket));
    if (!database) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid remote YouTube request arguments");
        return 500;
    }
    if (!authenticate(database,authorization_header,ticket->token_hash,&status,error))
        return status != 0 ? status : 500;
    if (!normalized_key(idempotency_header,ticket->idempotency_key,error)) return 400;
    ticket->database=database;
    return 200;
}

static int dispatch_authorized(const vr_remote_preflight *ticket,
                                const char *body, size_t body_length,
                                char **response_json, size_t *response_length,
                                vr_error *error) {
    vr_db_pool *database = ticket->database;
    const char *token_hash = ticket->token_hash;
    const char *idempotency_key = ticket->idempotency_key;
    char request_hash[65];
    char source_id[12];
    char *url = NULL;
    char *license = NULL;
    char *proof = NULL;
    char *canonical = NULL;
    char *replay = NULL;
    char *answer = NULL;
    size_t replay_length = 0U;
    size_t answer_length = 0U;
    bool has_auto_publish = false;
    bool auto_publish = false;
    int result_status = 500;
    vr_error local_error;
    vr_remote_dispatch dispatch;
    vr_remote_reserve_result reserved;
    static const char failed_response[] = "{\"detail\":\"pipeline dispatch failed\"}";
    if (response_json != NULL) *response_json = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (error == NULL) error = &local_error;
    if (database == NULL || response_json == NULL || response_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid remote YouTube request arguments");
        return 500;
    }
    vr_error_clear(error);
    if (body_length > VR_REMOTE_MAX_BODY) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "payload too large: remote YouTube request body exceeds 32 KiB");
        result_status = 413;
        goto done;
    }
    if (body == NULL && body_length != 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid input: remote YouTube request must be valid JSON");
        result_status = 400;
        goto done;
    }
    if (!parse_request(body, body_length, &url, &license, &proof,
                       &has_auto_publish, &auto_publish, &canonical,
                       request_hash, error)) {
        result_status = error_status(error);
        goto done;
    }
    if (!vr_youtube_video_id_from_url(url, source_id, error)) {
        result_status = 400;
        goto done;
    }
    reserved = reserve_request(database, token_hash, idempotency_key,
                               request_hash, &replay, &replay_length, error);
    if (reserved == VR_REMOTE_RESERVE_REPLAY) {
        *response_json = replay;
        *response_length = replay_length;
        replay = NULL;
        result_status = 200;
        goto done;
    }
    if (reserved == VR_REMOTE_RESERVE_CONFLICT) {
        result_status = 409;
        goto done;
    }
    if (reserved == VR_REMOTE_RESERVE_RATE_LIMITED) {
        result_status = 429;
        goto done;
    }
    if (reserved != VR_REMOTE_RESERVE_NEW) {
        result_status = remote_error_status(error);
        goto done;
    }
    const bool created=create_auto_youtube(database,source_id,license,proof,true,NULL,NULL,NULL,&dispatch,error);
    const vr_remote_receipt_outcome receipt=created?remote_receipt_readback(database,&dispatch,error):VR_REMOTE_RECEIPT_FAILED;
    if (receipt==VR_REMOTE_RECEIPT_HELD) {
        /* Rust may panic on unrepresentable Chrono timestamps; a conservative
         * bound also cannot prove successful or failed decode. Never persist
         * a fabricated completed/failed receipt or retry this reservation. */
        result_status=502;goto done;
    }
    if (receipt!=VR_REMOTE_RECEIPT_OK) {
        vr_error dispatch_error = *error;
        if (!settle_request(database, token_hash, idempotency_key,
                            failed_response, false, error)) {
            result_status = remote_error_status(error);
            goto done;
        }
        *error = dispatch_error;
        result_status = remote_error_status(&dispatch_error);
        goto done;
    }
    if (!make_response(&dispatch, source_id, &answer, &answer_length, error) ||
        !settle_request(database, token_hash, idempotency_key, answer, true, error)) {
        result_status = remote_error_status(error);
        goto done;
    }
    *response_json = answer;
    *response_length = answer_length;
    answer = NULL;
    result_status = 200;
    vr_error_clear(error);
done:
    if(result_status==502)vr_error_set(error,VR_ERROR_UNAVAILABLE,"upstream temporarily unavailable");
    vr_crypto_clear(request_hash, sizeof(request_hash));
    free(url);
    free(license);
    free(proof);
    free(canonical);
    free(replay);
    free(answer);
    return result_status;
}

int vr_remote_auto_youtube_post(vr_db_pool *database,
                                const char *authorization_header,
                                const char *idempotency_header,
                                const char *body, size_t body_length,
                                char **response_json, size_t *response_length,
                                vr_error *error) {
    vr_remote_preflight ticket={0};
    vr_error local_error;
    if (response_json) *response_json=NULL;
    if (response_length) *response_length=0U;
    if (!error) error=&local_error;
    if (!response_json||!response_length) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid remote YouTube request arguments");
        return 500;
    }
    int status=preflight_authorize(database,authorization_header,idempotency_header,&ticket,error);
    if(status==200) status=dispatch_authorized(&ticket,body,body_length,response_json,response_length,error);
    vr_crypto_clear(&ticket,sizeof(ticket));
    return status;
}

static bool staged_gate(const vr_remote_preflight_gate *gate) {
#if defined(VR_REMOTE_REVIEWED_FIXTURE_ONLY) && VR_REMOTE_REVIEWED_FIXTURE_ONLY == 1
    return gate&&gate->owned_database_validated&&gate->raw_target_validated&&gate->ordered_headers_validated;
#else
    (void)gate;
    return false;
#endif
}

static int staged_closed(vr_error *error) {
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"remote YouTube staged intake gate closed");
    return 503;
}

int vr_remote_preflight_begin(vr_db_pool *database,const vr_remote_preflight_gate *gate,
    const char *authorization,const char *idempotency,vr_remote_preflight **out,vr_error *error) {
    vr_error local_error;
    if(!error)error=&local_error;
    if(!out||*out){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"remote preflight requires empty owned slot");
        return 500;
    }
    if(!staged_gate(gate))return staged_closed(error);
    vr_remote_preflight *ticket=calloc(1,sizeof(*ticket));
    if(!ticket){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"remote preflight allocation failed");return 500;}
    int status=preflight_authorize(database,authorization,idempotency,ticket,error);
    if(status!=200){vr_crypto_clear(ticket,sizeof(*ticket));free(ticket);return status;}
    *out=ticket;
    return 200;
}

void vr_remote_preflight_abort(vr_remote_preflight **owner) {
    if(!owner||!*owner)return;
    vr_remote_preflight *ticket=*owner;
    *owner=NULL;
    vr_crypto_clear(ticket,sizeof(*ticket));
    free(ticket);
}

int vr_remote_preflight_consume(vr_remote_preflight **owner,const vr_remote_preflight_gate *gate,
    const char *body,size_t body_length,char **response,size_t *response_length,vr_error *error) {
    vr_error local_error;
    if(!error)error=&local_error;
    if(response&&*response){
        /* Reject an occupied output without discarding it; ticket remains
         * one-shot even on caller error, as the original staged contract. */
        vr_remote_preflight_abort(owner);
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"remote response requires empty owned slot");
        return 500;
    }
    if(response)*response=NULL;
    if(response_length)*response_length=0U;
    /* Transfer ownership even on rejection; never leave a reusable ticket.
     * The DB pool must outlive its sole owning request context. */
    vr_remote_preflight *ticket=owner?*owner:NULL;
    if(owner)*owner=NULL;
    int status=503;
    if(!staged_gate(gate)||!ticket)status=staged_closed(error);
    else if(!response||!response_length){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid remote YouTube request arguments");status=500;
    } else status=dispatch_authorized(ticket,body,body_length,response,response_length,error);
    vr_remote_preflight_abort(&ticket);
    return status;
}
