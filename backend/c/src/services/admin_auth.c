#include "videoroll/admin_auth.h"

#include "videoroll/auth.h"
#include "videoroll/crypto.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VR_ADMIN_PASSWORD_MAX_BYTES 1024U
#define VR_ADMIN_HASH_CAPACITY 512U
#define VR_ADMIN_MAX_FAILED_ATTEMPTS 5
#define VR_ADMIN_LOGIN_BURST_SECONDS 60U
#define VR_ADMIN_COOKIE_MAX_AGE_SECONDS 15552000LL

typedef enum {
    VR_AUTH_ENDPOINT_LOGIN = 0,
    VR_AUTH_ENDPOINT_SETUP
} vr_auth_endpoint;

typedef struct {
    char source_key[65];
    char source_ip[65];
    vr_auth_endpoint endpoint;
    int attempts;
    unsigned int retry_after;
} vr_auth_attempt;

static bool hex_encode(const unsigned char *input, size_t input_length,
                       char *output, size_t output_capacity) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    if (input == NULL || output == NULL || input_length > (SIZE_MAX - 1U) / 2U ||
        output_capacity < input_length * 2U + 1U) {
        return false;
    }
    for (index = 0U; index < input_length; ++index) {
        output[index * 2U] = digits[input[index] >> 4U];
        output[index * 2U + 1U] = digits[input[index] & 0x0fU];
    }
    output[input_length * 2U] = '\0';
    return true;
}

static bool parse_positive_int(const char *text, size_t length, int *value) {
    char copy[32];
    char *end = NULL;
    long parsed;
    if (text == NULL || length == 0U || length >= sizeof(copy) || value == NULL) {
        return false;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    errno = 0;
    parsed = strtol(copy, &end, 10);
    if (errno != 0 || end == copy || *end != '\0' || parsed < 0L || parsed > INT_MAX) {
        return false;
    }
    *value = (int)parsed;
    return true;
}

static bool parse_boolean(const char *text, size_t length, bool *value) {
    if (text == NULL || value == NULL) return false;
    if ((length == 1U && text[0] == 't') ||
        (length == 4U && memcmp(text, "true", 4U) == 0)) {
        *value = true;
        return true;
    }
    if ((length == 1U && text[0] == 'f') ||
        (length == 5U && memcmp(text, "false", 5U) == 0)) {
        *value = false;
        return true;
    }
    return false;
}

static unsigned int lockout_seconds(int attempts) {
    unsigned int seconds = 120U;
    int shifts = attempts - VR_ADMIN_MAX_FAILED_ATTEMPTS;
    if (attempts < VR_ADMIN_MAX_FAILED_ATTEMPTS) {
        return VR_ADMIN_LOGIN_BURST_SECONDS;
    }
    if (shifts > 16) {
        shifts = 16;
    }
    while (shifts-- > 0 && seconds < 3600U) {
        seconds = seconds > 1800U ? 3600U : seconds * 2U;
    }
    return seconds > 3600U ? 3600U : seconds;
}

static const char *endpoint_name(vr_auth_endpoint endpoint) {
    return endpoint == VR_AUTH_ENDPOINT_SETUP ? "setup" : "login";
}

static void make_reply(vr_admin_auth_reply *reply, unsigned int status,
                       const char *detail) {
    if (reply == NULL) {
        return;
    }
    memset(reply, 0, sizeof(*reply));
    reply->status = status;
    if (detail == NULL) {
        (void)snprintf(reply->body, sizeof(reply->body), "{}");
    } else {
        (void)snprintf(reply->body, sizeof(reply->body), "{\"detail\":\"%s\"}", detail);
    }
}

static void make_throttled_reply(vr_admin_auth_reply *reply, unsigned int retry_after) {
    make_reply(reply, 429U, "too many authentication attempts");
    (void)snprintf(reply->retry_after, sizeof(reply->retry_after), "%u", retry_after);
}

static bool transaction_query(vr_db_transaction *transaction, const char *sql,
                              int parameter_count, const char *const parameters[],
                              vr_db_result **result, vr_error *error) {
    return vr_db_transaction_query(transaction, sql, parameter_count, parameters,
                                   result, error);
}

static bool execute_transaction(vr_db_transaction *transaction, const char *sql,
                                int parameter_count, const char *const parameters[],
                                vr_error *error) {
    vr_db_result *result = NULL;
    if (!transaction_query(transaction, sql, parameter_count, parameters, &result, error)) {
        return false;
    }
    vr_db_result_free(result);
    return true;
}

static bool make_source_key(vr_auth_endpoint endpoint, const char *source_ip,
                            char output[65]) {
    unsigned char digest[32];
    char input[80];
    int length;
    if (source_ip == NULL || source_ip[0] == '\0') {
        source_ip = "unknown";
    }
    if (strlen(source_ip) >= 65U) {
        return false;
    }
    if (endpoint == VR_AUTH_ENDPOINT_SETUP) {
        length = snprintf(input, sizeof(input), "setup:%s", source_ip);
    } else {
        length = snprintf(input, sizeof(input), "%s", source_ip);
    }
    if (length < 0 || (size_t)length >= sizeof(input) ||
        !vr_crypto_sha256((const unsigned char *)input, (size_t)length, digest) ||
        !hex_encode(digest, sizeof(digest), output, 65U)) {
        vr_crypto_clear(digest, sizeof(digest));
        vr_crypto_clear(input, sizeof(input));
        return false;
    }
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(input, sizeof(input));
    return true;
}

static bool reserve_attempt(vr_db_pool *database, vr_auth_endpoint endpoint,
                            const char *source_ip, vr_auth_attempt *attempt,
                            vr_error *error) {
    static const char insert_query[] =
        "INSERT INTO auth_login_limits(source_key,failures) VALUES($1,0) "
        "ON CONFLICT(source_key) DO NOTHING";
    static const char select_query[] =
        "SELECT failures,COALESCE(blocked_until>clock_timestamp(),"
        "window_started+interval '60 seconds'>clock_timestamp()) "
        "FROM auth_login_limits WHERE source_key=$1 FOR UPDATE";
    static const char update_query[] =
        "UPDATE auth_login_limits SET failures=$2::integer,window_started=clock_timestamp(),"
        "blocked_until=CASE WHEN $2::integer>=5 THEN "
        "clock_timestamp()+make_interval(secs=>$3::integer) ELSE NULL END "
        "WHERE source_key=$1";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[3];
    const char *failure_text;
    const char *active_text;
    size_t failure_length = 0U;
    size_t active_length = 0U;
    int previous;
    int attempts;
    bool active;
    bool succeeded = false;

    memset(attempt, 0, sizeof(*attempt));
    attempt->endpoint = endpoint;
    (void)snprintf(attempt->source_ip, sizeof(attempt->source_ip), "%s",
                   source_ip == NULL || source_ip[0] == '\0' ? "unknown" : source_ip);
    if (!make_source_key(endpoint, attempt->source_ip, attempt->source_key)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to derive authentication bucket key");
        return false;
    }
    if (!vr_db_transaction_begin(database, &transaction, error)) {
        return false;
    }
    parameters[0] = attempt->source_key;
    if (!execute_transaction(transaction, insert_query, 1, parameters, error) ||
        !transaction_query(transaction, select_query, 1, parameters, &result, error)) {
        goto cleanup;
    }
    if (vr_db_result_rows(result) != 1U ||
        (failure_text = vr_db_result_value(result, 0U, 0U, &failure_length)) == NULL ||
        (active_text = vr_db_result_value(result, 0U, 1U, &active_length)) == NULL ||
        !parse_positive_int(failure_text, failure_length, &previous) ||
        !parse_boolean(active_text, active_length, &active)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "authentication limiter returned invalid state");
        goto cleanup;
    }
    if (active) {
        if (previous < 0) {
            previous = 0;
        }
        attempts = previous < 1000000 ? previous + 1 : 1000000;
    } else {
        attempts = 1;
    }
    vr_db_result_free(result);
    result = NULL;
    attempt->attempts = attempts;
    attempt->retry_after = lockout_seconds(attempts);
    {
        char attempts_text[32];
        char seconds_text[32];
        const int attempts_length = snprintf(attempts_text, sizeof(attempts_text), "%d", attempts);
        const int seconds_length = snprintf(seconds_text, sizeof(seconds_text), "%u", attempt->retry_after);
        if (attempts_length < 0 || (size_t)attempts_length >= sizeof(attempts_text) ||
            seconds_length < 0 || (size_t)seconds_length >= sizeof(seconds_text)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize authentication counter");
            goto cleanup;
        }
        parameters[0] = attempt->source_key;
        parameters[1] = attempts_text;
        parameters[2] = seconds_text;
        if (!execute_transaction(transaction, update_query, 3, parameters, error)) {
            goto cleanup;
        }
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        return false;
    }
    transaction = NULL;
    succeeded = true;

cleanup:
    vr_db_result_free(result);
    if (transaction != NULL) {
        vr_db_transaction_rollback(transaction);
    }
    return succeeded;
}

static bool random_uuid_text(char output[37]) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t index;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (index = 0U; index < sizeof(bytes); ++index) {
        const size_t offset = index * 2U + (index >= 4U ? 1U : 0U) +
                              (index >= 6U ? 1U : 0U) + (index >= 8U ? 1U : 0U) +
                              (index >= 10U ? 1U : 0U);
        output[offset] = digits[bytes[index] >> 4U];
        output[offset + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[8] = '-';
    output[13] = '-';
    output[18] = '-';
    output[23] = '-';
    output[36] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool audit_event(vr_db_transaction *transaction, vr_auth_endpoint endpoint,
                        const char *source_ip, const char *event, const char *outcome,
                        const char *error_code, const char *payload_json,
                        vr_error *error) {
    static const char query[] =
        "INSERT INTO security_audit_events(id,event_type,actor_type,outcome,source_ip,"
        "payload_json,error_code) VALUES($1,$2,'admin',$3,$4,$5::jsonb,$6)";
    char id[37];
    char event_type[64];
    const char *parameters[6];
    int length;
    if (!random_uuid_text(id)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to generate authentication audit ID");
        return false;
    }
    length = snprintf(event_type, sizeof(event_type), "admin.%s.%s",
                      endpoint_name(endpoint), event);
    if (length < 0 || (size_t)length >= sizeof(event_type)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "authentication audit event exceeds its limit");
        return false;
    }
    parameters[0] = id;
    parameters[1] = event_type;
    parameters[2] = outcome;
    parameters[3] = source_ip;
    parameters[4] = payload_json;
    parameters[5] = error_code;
    return execute_transaction(transaction, query, 6, parameters, error);
}

static bool record_failure(vr_db_pool *database, const vr_auth_attempt *attempt,
                           const char *code, vr_error *error) {
    vr_db_transaction *transaction = NULL;
    char payload[128];
    const bool throttled = attempt->attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS;
    const char *event = throttled ? "throttle" : "failure";
    const char *outcome = throttled ? "throttled" : "failure";
    const char *event_code = throttled ? "rate_limited" : code;
    int length;
    bool succeeded = false;
    if (throttled) {
        length = snprintf(payload, sizeof(payload),
                          "{\"attempts\":%d,\"retry_after\":%u}",
                          attempt->attempts, attempt->retry_after);
    } else {
        length = snprintf(payload, sizeof(payload), "{\"attempts\":%d}", attempt->attempts);
    }
    if (length < 0 || (size_t)length >= sizeof(payload) ||
        !vr_db_transaction_begin(database, &transaction, error)) {
        return false;
    }
    if (!audit_event(transaction, attempt->endpoint, attempt->source_ip,
                     event, outcome, event_code, payload, error)) {
        goto cleanup;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        return false;
    }
    transaction = NULL;
    succeeded = true;

cleanup:
    if (transaction != NULL) {
        vr_db_transaction_rollback(transaction);
    }
    return succeeded;
}

static bool record_limiter_unavailable(vr_db_pool *database,
                                       vr_auth_endpoint endpoint,
                                       const char *source_ip) {
    vr_db_transaction *transaction = NULL;
    vr_error ignored;
    if (!vr_db_transaction_begin(database, &transaction, &ignored)) {
        return false;
    }
    if (!audit_event(transaction, endpoint, source_ip, "failure", "failure",
                     "rate_limiter_unavailable", "{}", &ignored)) {
        vr_db_transaction_rollback(transaction);
        return false;
    }
    return vr_db_transaction_commit(transaction, &ignored);
}

static bool record_success(vr_db_transaction *transaction,
                           const vr_auth_attempt *attempt, vr_error *error) {
    const char *parameters[1] = {attempt->source_key};
    if (!execute_transaction(transaction,
            "DELETE FROM auth_login_limits WHERE source_key=$1", 1, parameters, error)) {
        return false;
    }
    return audit_event(transaction, attempt->endpoint, attempt->source_ip,
                       "success", "success", NULL, "{}", error);
}

static bool base64url_decode(const char *input, size_t input_length,
                             unsigned char *output, size_t capacity,
                             size_t *output_length) {
    return vr_crypto_base64url_decode(input, input_length, output, capacity, output_length);
}

static bool verify_password(const char *password, size_t password_length,
                            const char *encoded) {
    static const char prefix[] = "pbkdf2_sha256$";
    const char *separator_one;
    const char *separator_two;
    const char *salt_text;
    const char *digest_text;
    char iterations_text[24];
    char *end = NULL;
    unsigned long iterations;
    unsigned char salt[128];
    unsigned char expected[32];
    unsigned char actual[32];
    size_t salt_length = 0U;
    size_t expected_length = 0U;
    size_t iterations_length;
    bool valid = false;
    if (password == NULL || password_length == 0U || encoded == NULL ||
        strlen(encoded) >= VR_ADMIN_HASH_CAPACITY || strncmp(encoded, prefix, sizeof(prefix) - 1U) != 0) {
        return false;
    }
    separator_one = strchr(encoded + sizeof(prefix) - 1U, '$');
    if (separator_one == NULL) {
        return false;
    }
    separator_two = strchr(separator_one + 1U, '$');
    if (separator_two == NULL || strchr(separator_two + 1U, '$') != NULL) {
        return false;
    }
    iterations_length = (size_t)(separator_one - (encoded + sizeof(prefix) - 1U));
    if (iterations_length == 0U || iterations_length >= sizeof(iterations_text)) {
        return false;
    }
    memcpy(iterations_text, encoded + sizeof(prefix) - 1U, iterations_length);
    iterations_text[iterations_length] = '\0';
    errno = 0;
    iterations = strtoul(iterations_text, &end, 10);
    if (errno != 0 || end == iterations_text || *end != '\0' ||
        iterations < 1UL || iterations > 2000000UL) {
        return false;
    }
    salt_text = separator_one + 1U;
    digest_text = separator_two + 1U;
    if (!base64url_decode(salt_text, (size_t)(separator_two - salt_text),
                          salt, sizeof(salt), &salt_length) || salt_length == 0U ||
        !base64url_decode(digest_text, strlen(digest_text), expected,
                          sizeof(expected), &expected_length) || expected_length != sizeof(expected)) {
        goto cleanup;
    }
    if (!vr_crypto_pbkdf2_sha256(password, password_length, salt, salt_length,
                                (uint32_t)iterations, actual, sizeof(actual))) {
        goto cleanup;
    }
    valid = vr_crypto_constant_time_equal(actual, expected, sizeof(expected));

cleanup:
    vr_crypto_clear(salt, sizeof(salt));
    vr_crypto_clear(expected, sizeof(expected));
    vr_crypto_clear(actual, sizeof(actual));
    vr_crypto_clear(iterations_text, sizeof(iterations_text));
    return valid;
}

static size_t utf8_character_count(const char *value, size_t length, bool *valid) {
    size_t index = 0U;
    size_t count = 0U;
    *valid = false;
    if (value == NULL) {
        return 0U;
    }
    while (index < length) {
        const unsigned char first = (unsigned char)value[index];
        size_t extra;
        uint32_t codepoint;
        if (first < 0x80U) {
            extra = 0U;
            codepoint = first;
        } else if (first >= 0xc2U && first <= 0xdfU) {
            extra = 1U;
            codepoint = first & 0x1fU;
        } else if (first >= 0xe0U && first <= 0xefU) {
            extra = 2U;
            codepoint = first & 0x0fU;
        } else if (first >= 0xf0U && first <= 0xf4U) {
            extra = 3U;
            codepoint = first & 0x07U;
        } else {
            return count;
        }
        if (extra > length - index - 1U) {
            return count;
        }
        for (size_t offset = 1U; offset <= extra; ++offset) {
            const unsigned char next = (unsigned char)value[index + offset];
            if ((next & 0xc0U) != 0x80U) {
                return count;
            }
            codepoint = (codepoint << 6U) | (uint32_t)(next & 0x3fU);
        }
        if ((extra == 1U && codepoint < 0x80U) ||
            (extra == 2U && codepoint < 0x800U) ||
            (extra == 3U && codepoint < 0x10000U) ||
            (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU) {
            return count;
        }
        index += extra + 1U;
        ++count;
    }
    *valid = true;
    return count;
}

static bool encode_password(const char *password, size_t password_length,
                            char output[VR_ADMIN_HASH_CAPACITY]) {
    unsigned char salt[16];
    unsigned char digest[32];
    char salt_text[32];
    char digest_text[48];
    size_t salt_text_length = 0U;
    size_t digest_text_length = 0U;
    bool valid_utf8;
    const size_t characters = utf8_character_count(password, password_length, &valid_utf8);
    int length;
    bool succeeded = false;
    if (!valid_utf8 || characters < 8U || characters > 128U ||
        !vr_crypto_random_bytes(salt, sizeof(salt))) {
        goto cleanup;
    }
    salt[6] = (unsigned char)((salt[6] & 0x0fU) | 0x40U);
    salt[8] = (unsigned char)((salt[8] & 0x3fU) | 0x80U);
    if (!vr_crypto_pbkdf2_sha256(password, password_length, salt, sizeof(salt),
                                200000U, digest, sizeof(digest)) ||
        !vr_crypto_base64url_encode(salt, sizeof(salt), salt_text,
                                    sizeof(salt_text), &salt_text_length) ||
        !vr_crypto_base64url_encode(digest, sizeof(digest), digest_text,
                                    sizeof(digest_text), &digest_text_length)) {
        goto cleanup;
    }
    length = snprintf(output, VR_ADMIN_HASH_CAPACITY,
                      "pbkdf2_sha256$200000$%.*s$%.*s",
                      (int)salt_text_length, salt_text,
                      (int)digest_text_length, digest_text);
    succeeded = length >= 0 && (size_t)length < VR_ADMIN_HASH_CAPACITY;

cleanup:
    if (!succeeded) {
        output[0] = '\0';
    }
    vr_crypto_clear(salt, sizeof(salt));
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(salt_text, sizeof(salt_text));
    vr_crypto_clear(digest_text, sizeof(digest_text));
    return succeeded;
}

static bool mint_cookie(const char *internal_secret, const char *password_hash,
                        char output[256]) {
    static const char cookie_secret_label[] = "videoroll-admin-cookie:v1";
    static const char signing_label[] = "videoroll-admin-cookie-key:v1:";
    unsigned char random_bytes[32];
    unsigned char secret_digest[32];
    unsigned char signing_key[32];
    unsigned char mac[32];
    char token[65];
    char cookie_secret[68];
    char signing_input[VR_ADMIN_HASH_CAPACITY + 128U];
    char message[128];
    char encoded_mac[48];
    size_t encoded_mac_length = 0U;
    const time_t now = time(NULL);
    long long expires;
    int length;
    size_t index;
    bool succeeded = false;

    if (internal_secret == NULL || password_hash == NULL || now == (time_t)-1 ||
        !vr_crypto_random_bytes(random_bytes, sizeof(random_bytes))) {
        goto cleanup;
    }
    random_bytes[6] = (unsigned char)((random_bytes[6] & 0x0fU) | 0x40U);
    random_bytes[8] = (unsigned char)((random_bytes[8] & 0x3fU) | 0x80U);
    random_bytes[22] = (unsigned char)((random_bytes[22] & 0x0fU) | 0x40U);
    random_bytes[24] = (unsigned char)((random_bytes[24] & 0x3fU) | 0x80U);
    if (!hex_encode(random_bytes, sizeof(random_bytes), token, sizeof(token)) ||
        !vr_crypto_hmac_sha256((const unsigned char *)internal_secret, strlen(internal_secret),
                               (const unsigned char *)cookie_secret_label,
                               sizeof(cookie_secret_label) - 1U, secret_digest) ||
        !hex_encode(secret_digest, sizeof(secret_digest), cookie_secret + 3U,
                    sizeof(cookie_secret) - 3U)) {
        goto cleanup;
    }
    memcpy(cookie_secret, "v1.", 3U);
    length = snprintf(signing_input, sizeof(signing_input), "%s%s:%s",
                      signing_label, cookie_secret, password_hash);
    if (length < 0 || (size_t)length >= sizeof(signing_input) ||
        !vr_crypto_sha256((const unsigned char *)signing_input, (size_t)length,
                          signing_key)) {
        goto cleanup;
    }
    expires = (long long)now + VR_ADMIN_COOKIE_MAX_AGE_SECONDS;
    length = snprintf(message, sizeof(message), "%s.%lld", token, expires);
    if (length < 0 || (size_t)length >= sizeof(message) ||
        !vr_crypto_hmac_sha256(signing_key, sizeof(signing_key),
                               (const unsigned char *)message, (size_t)length, mac) ||
        !vr_crypto_base64url_encode(mac, sizeof(mac), encoded_mac,
                                    sizeof(encoded_mac), &encoded_mac_length)) {
        goto cleanup;
    }
    length = snprintf(output, 256U, "%s.%lld.%.*s", token, expires,
                      (int)encoded_mac_length, encoded_mac);
    succeeded = length >= 0 && length < 256;
    for (index = 0U; index < sizeof(random_bytes); ++index) {
        random_bytes[index] = 0U;
    }

cleanup:
    if (!succeeded) {
        output[0] = '\0';
    }
    vr_crypto_clear(random_bytes, sizeof(random_bytes));
    vr_crypto_clear(secret_digest, sizeof(secret_digest));
    vr_crypto_clear(signing_key, sizeof(signing_key));
    vr_crypto_clear(mac, sizeof(mac));
    vr_crypto_clear(token, sizeof(token));
    vr_crypto_clear(cookie_secret, sizeof(cookie_secret));
    vr_crypto_clear(signing_input, sizeof(signing_input));
    vr_crypto_clear(message, sizeof(message));
    vr_crypto_clear(encoded_mac, sizeof(encoded_mac));
    return succeeded;
}

static bool commit_success(vr_db_transaction *transaction,
                           const vr_auth_attempt *attempt, vr_error *error) {
    if (!record_success(transaction, attempt, error)) {
        return false;
    }
    return true;
}

static bool begin_or_reply(vr_db_pool *database, vr_auth_endpoint endpoint,
                           const char *source_ip, vr_auth_attempt *attempt,
                           vr_admin_auth_reply *reply, vr_error *error) {
    if (reserve_attempt(database, endpoint, source_ip, attempt, error)) {
        if (attempt->attempts > VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            if (!record_failure(database, attempt, "rate_limited", error)) {
                make_reply(reply, 500U, "internal server error");
                return true;
            }
            make_throttled_reply(reply, attempt->retry_after);
            return true;
        }
        return false;
    }
    (void)record_limiter_unavailable(database, endpoint, source_ip);
    make_reply(reply, 503U, "authentication rate limiter unavailable");
    return true;
}

bool vr_admin_login(vr_db_pool *database, const vr_config *config,
                    const char *source_ip, const char *password,
                    size_t password_length, vr_admin_auth_reply *reply,
                    vr_error *error) {
    vr_auth_attempt attempt;
    vr_db_transaction *transaction = NULL;
    char stored[VR_ADMIN_HASH_CAPACITY];
    char cookie[256];
    char set_cookie[512];
    const char *secret;
    int length;

    if (database == NULL || config == NULL || reply == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid admin login arguments");
        return false;
    }
    memset(reply, 0, sizeof(*reply));
    secret = config->legacy_internal_secret;
    if (secret == NULL || secret[0] == '\0') {
        make_reply(reply, 502U, "upstream temporarily unavailable");
        vr_error_clear(error);
        return true;
    }
    if (!vr_auth_load_admin_password_hash(database, stored, sizeof(stored), error)) {
        return false;
    }
    if (begin_or_reply(database, VR_AUTH_ENDPOINT_LOGIN, source_ip,
                       &attempt, reply, error)) {
        return true;
    }
    if (stored[0] == '\0') {
        if (!record_failure(database, &attempt, "password_not_set", error)) {
            return false;
        }
        if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            make_throttled_reply(reply, attempt.retry_after);
        } else {
            make_reply(reply, 400U, "invalid input: admin password is not set");
        }
        vr_crypto_clear(stored, sizeof(stored));
        return true;
    }
    if (password_length <= VR_ADMIN_PASSWORD_MAX_BYTES &&
        verify_password(password, password_length, stored)) {
        if (!vr_db_transaction_begin(database, &transaction, error)) {
            return false;
        }
        if (!commit_success(transaction, &attempt, error)) {
            vr_db_transaction_rollback(transaction);
            return false;
        }
        if (!vr_db_transaction_commit(transaction, error)) {
            return false;
        }
        transaction = NULL;
        if (!mint_cookie(secret, stored, cookie)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to mint admin authentication cookie");
            return false;
        }
        length = snprintf(set_cookie, sizeof(set_cookie),
                          "videoroll_admin_device=%s; Max-Age=%lld; Path=/; "
                          "HttpOnly; SameSite=Lax; %s",
                          cookie, VR_ADMIN_COOKIE_MAX_AGE_SECONDS,
                          config->secure_cookies ? "Secure; " : "");
        if (length < 0 || (size_t)length >= sizeof(set_cookie)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "admin authentication cookie exceeds its limit");
            return false;
        }
        reply->status = 200U;
        (void)snprintf(reply->body, sizeof(reply->body),
                       "{\"password_set\":true,\"trusted\":true}");
        (void)snprintf(reply->set_cookie, sizeof(reply->set_cookie), "%s", set_cookie);
        vr_crypto_clear(cookie, sizeof(cookie));
        vr_crypto_clear(set_cookie, sizeof(set_cookie));
        vr_crypto_clear(stored, sizeof(stored));
        vr_error_clear(error);
        return true;
    }
    if (!record_failure(database, &attempt, "invalid_password", error)) {
        return false;
    }
    if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
        make_throttled_reply(reply, attempt.retry_after);
    } else {
        make_reply(reply, 401U, "not authorized");
    }
    vr_crypto_clear(stored, sizeof(stored));
    return true;
}

bool vr_admin_setup(vr_db_pool *database, const vr_config *config,
                    const char *source_ip, const char *bootstrap_secret,
                    size_t bootstrap_secret_length, const char *password,
                    size_t password_length, vr_admin_auth_reply *reply,
                    vr_error *error) {
    static const char insert_setting[] =
        "INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth','{}'::jsonb,1) "
        "ON CONFLICT(key) DO NOTHING";
    static const char check_setting[] =
        "SELECT COALESCE(value_json->>'bootstrap_consumed'='true',false),"
        "COALESCE(NULLIF(value_json->>'password_hash','') IS NOT NULL,false) "
        "FROM app_settings WHERE key='admin.auth' FOR UPDATE";
    static const char update_setting[] =
        "UPDATE app_settings SET value_json=jsonb_set(jsonb_set(value_json,"
        "'{bootstrap_consumed}','true'::jsonb,true),'{password_hash}',to_jsonb($1::text),true),"
        "version=version+1,updated_at=now() WHERE key='admin.auth'";
    vr_auth_attempt attempt;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char encoded[VR_ADMIN_HASH_CAPACITY];
    const char *parameters[1];
    size_t first_flag_length = 0U;
    size_t second_flag_length = 0U;
    const char *consumed;
    const char *password_set;
    bool bootstrap_consumed;
    bool password_is_set;
    bool already_setup;
    int length;

    if (database == NULL || config == NULL || reply == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid admin setup arguments");
        return false;
    }
    memset(reply, 0, sizeof(*reply));
    if (begin_or_reply(database, VR_AUTH_ENDPOINT_SETUP, source_ip,
                       &attempt, reply, error)) {
        return true;
    }
    if (config->bootstrap_secret == NULL || config->bootstrap_secret[0] == '\0') {
        if (!record_failure(database, &attempt, "bootstrap_unavailable", error)) {
            return false;
        }
        if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            make_throttled_reply(reply, attempt.retry_after);
        } else {
            make_reply(reply, 502U, "upstream temporarily unavailable");
        }
        return true;
    }
    if (bootstrap_secret == NULL || strlen(config->bootstrap_secret) != bootstrap_secret_length ||
        !vr_crypto_constant_time_equal(
            (const unsigned char *)config->bootstrap_secret,
            (const unsigned char *)(bootstrap_secret == NULL ? "" : bootstrap_secret),
            bootstrap_secret_length)) {
        if (!record_failure(database, &attempt, "invalid_bootstrap_secret", error)) {
            return false;
        }
        if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            make_throttled_reply(reply, attempt.retry_after);
        } else {
            make_reply(reply, 401U, "not authorized");
        }
        return true;
    }
    if (!encode_password(password, password_length, encoded)) {
        if (!record_failure(database, &attempt, "invalid_password", error)) {
            return false;
        }
        if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            make_throttled_reply(reply, attempt.retry_after);
        } else {
            make_reply(reply, 400U, "invalid input: password must contain 8–128 characters");
        }
        return true;
    }
    if (!vr_db_transaction_begin(database, &transaction, error)) {
        vr_crypto_clear(encoded, sizeof(encoded));
        return false;
    }
    if (!execute_transaction(transaction, insert_setting, 0, NULL, error) ||
        !transaction_query(transaction, check_setting, 0, NULL, &result, error)) {
        goto cleanup;
    }
    if (vr_db_result_rows(result) != 1U ||
        (consumed = vr_db_result_value(result, 0U, 0U, &first_flag_length)) == NULL ||
        (password_set = vr_db_result_value(result, 0U, 1U, &second_flag_length)) == NULL ||
        !parse_boolean(consumed, first_flag_length, &bootstrap_consumed) ||
        !parse_boolean(password_set, second_flag_length, &password_is_set)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "admin setup state is missing");
        goto cleanup;
    }
    already_setup = bootstrap_consumed || password_is_set;
    vr_db_result_free(result);
    result = NULL;
    if (already_setup) {
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        if (!record_failure(database, &attempt, "password_already_set", error)) {
            vr_crypto_clear(encoded, sizeof(encoded));
            return false;
        }
        vr_crypto_clear(encoded, sizeof(encoded));
        if (attempt.attempts >= VR_ADMIN_MAX_FAILED_ATTEMPTS) {
            make_throttled_reply(reply, attempt.retry_after);
        } else {
            make_reply(reply, 409U, "conflict: admin setup already completed");
        }
        return true;
    }
    parameters[0] = encoded;
    if (!execute_transaction(transaction, update_setting, 1, parameters, error) ||
        !record_success(transaction, &attempt, error)) {
        goto cleanup;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        vr_crypto_clear(encoded, sizeof(encoded));
        return false;
    }
    transaction = NULL;
    length = snprintf(reply->body, sizeof(reply->body),
                      "{\"password_set\":true,\"trusted\":false}");
    if (length < 0 || (size_t)length >= sizeof(reply->body)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize admin setup response");
        vr_crypto_clear(encoded, sizeof(encoded));
        return false;
    }
    reply->status = 201U;
    vr_crypto_clear(encoded, sizeof(encoded));
    vr_error_clear(error);
    return true;

cleanup:
    vr_db_result_free(result);
    if (transaction != NULL) {
        vr_db_transaction_rollback(transaction);
    }
    vr_crypto_clear(encoded, sizeof(encoded));
    return false;
}
