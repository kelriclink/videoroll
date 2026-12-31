#define _POSIX_C_SOURCE 200809L

#include "videoroll/auth.h"
#include "videoroll/crypto.h"

#include <errno.h>
#include <stdint.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VR_AUTH_HASH_CAPACITY 512U
#define VR_AUTH_COOKIE_CAPACITY 2048U

static bool hex_encode(const unsigned char *input, size_t input_length,
                       char *output, size_t output_capacity) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    if (output_capacity < input_length * 2U + 1U) {
        return false;
    }
    for (index = 0U; index < input_length; ++index) {
        output[index * 2U] = digits[input[index] >> 4U];
        output[index * 2U + 1U] = digits[input[index] & 0x0fU];
    }
    output[input_length * 2U] = '\0';
    return true;
}

static bool contains_non_whitespace(const char *value) {
    const unsigned char *cursor = (const unsigned char *)value;
    if (value == NULL) {
        return false;
    }
    while (*cursor != '\0') {
        if (isspace(*cursor) == 0) {
            return true;
        }
        ++cursor;
    }
    return false;
}

static bool cookie_value(const char *cookie_header, char output[VR_AUTH_COOKIE_CAPACITY]) {
    static const char name[] = "videoroll_admin_device";
    const char *cursor = cookie_header;
    if (cookie_header == NULL) {
        return false;
    }
    while (*cursor != '\0') {
        const char *pair_start;
        const char *pair_end;
        const char *equals;
        const char *name_start;
        const char *name_end;
        const char *value_start;
        const char *value_end;
        size_t value_length;
        while (*cursor == ';' || *cursor == ' ' || *cursor == '\t') {
            ++cursor;
        }
        pair_start = cursor;
        pair_end = strchr(pair_start, ';');
        if (pair_end == NULL) {
            pair_end = pair_start + strlen(pair_start);
        }
        equals = memchr(pair_start, '=', (size_t)(pair_end - pair_start));
        if (equals != NULL) {
            name_start = pair_start;
            name_end = equals;
            while (name_start < name_end && (*name_start == ' ' || *name_start == '\t')) {
                ++name_start;
            }
            while (name_end > name_start && (name_end[-1] == ' ' || name_end[-1] == '\t')) {
                --name_end;
            }
            value_start = equals + 1;
            value_end = pair_end;
            while (value_start < value_end && (*value_start == ' ' || *value_start == '\t')) {
                ++value_start;
            }
            while (value_end > value_start && (value_end[-1] == ' ' || value_end[-1] == '\t')) {
                --value_end;
            }
            value_length = (size_t)(value_end - value_start);
            if ((size_t)(name_end - name_start) == sizeof(name) - 1U &&
                memcmp(name_start, name, sizeof(name) - 1U) == 0 &&
                value_length > 0U && value_length < VR_AUTH_COOKIE_CAPACITY) {
                memcpy(output, value_start, value_length);
                output[value_length] = '\0';
                return true;
            }
        }
        cursor = *pair_end == ';' ? pair_end + 1 : pair_end;
    }
    return false;
}

bool vr_auth_load_admin_password_hash(vr_db_pool *database, char *output,
                                      size_t output_capacity, vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    size_t length = 0U;
    if (database == NULL || output == NULL || output_capacity == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid admin password hash lookup");
        return false;
    }
    output[0] = '\0';
    if (!vr_db_query_params(database,
                           "SELECT value_json->>'password_hash' FROM app_settings "
                           "WHERE key='admin.auth'",
                           0, NULL, &result, error)) {
        return false;
    }
    if (vr_db_result_rows(result) > 0U && !vr_db_result_is_null(result, 0U, 0U)) {
        value = vr_db_result_value(result, 0U, 0U, &length);
        if (value == NULL || length >= output_capacity || length >= VR_AUTH_HASH_CAPACITY) {
            vr_db_result_free(result);
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "stored admin password hash exceeds its limit");
            return false;
        }
        memcpy(output, value, length);
        output[length] = '\0';
    }
    vr_db_result_free(result);
    vr_error_clear(error);
    return true;
}

bool vr_auth_admin_cookie_valid(const char *internal_api_secret,
                                const char *password_hash,
                                const char *cookie_header) {
    char cookie[VR_AUTH_COOKIE_CAPACITY];
    char message[VR_AUTH_COOKIE_CAPACITY + 24U];
    char cookie_secret[68];
    char signing_input[VR_AUTH_HASH_CAPACITY + 96U];
    unsigned char secret_digest[32];
    unsigned char signing_key[32];
    unsigned char expected_mac[32];
    unsigned char received_mac[64];
    size_t received_mac_length = 0U;
    char *first_dot;
    char *second_dot;
    char *expires_end = NULL;
    long long expires;
    const time_t now = time(NULL);
    int signing_length;
    int message_length;
    bool valid = false;

    if (!contains_non_whitespace(internal_api_secret) ||
        !contains_non_whitespace(password_hash) ||
        strlen(password_hash) >= VR_AUTH_HASH_CAPACITY ||
        !cookie_value(cookie_header, cookie)) {
        return false;
    }
    first_dot = strchr(cookie, '.');
    if (first_dot == NULL || first_dot == cookie) {
        return false;
    }
    second_dot = strchr(first_dot + 1, '.');
    if (second_dot == NULL || second_dot == first_dot + 1 || second_dot[1] == '\0' ||
        strchr(second_dot + 1, '.') != NULL) {
        return false;
    }
    const char *digits = first_dot + 1;
    if (*digits == '+' || *digits == '-') ++digits;
    if (digits == second_dot) return false;
    for (const char *p = digits; p < second_dot; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    errno = 0;
    expires = strtoll(first_dot + 1, &expires_end, 10);
    if (errno != 0 || expires_end != second_dot || now == (time_t)-1 ||
        (long long)now >= expires) {
        return false;
    }
    if (!vr_crypto_base64url_decode(second_dot + 1, strlen(second_dot + 1),
                                    received_mac, sizeof(received_mac), &received_mac_length) ||
        received_mac_length != sizeof(expected_mac)) {
        return false;
    }

    if (!vr_crypto_hmac_sha256((const unsigned char *)internal_api_secret,
                               strlen(internal_api_secret),
                               (const unsigned char *)"videoroll-admin-cookie:v1",
                               sizeof("videoroll-admin-cookie:v1") - 1U, secret_digest) ||
        !hex_encode(secret_digest, sizeof(secret_digest), cookie_secret + 3U,
                    sizeof(cookie_secret) - 3U)) {
        goto cleanup;
    }
    memcpy(cookie_secret, "v1.", 3U);
    signing_length = snprintf(signing_input, sizeof(signing_input),
                              "videoroll-admin-cookie-key:v1:%s:%s",
                              cookie_secret, password_hash);
    if (signing_length < 0 || (size_t)signing_length >= sizeof(signing_input) ||
        !vr_crypto_sha256((const unsigned char *)signing_input,
                          (size_t)signing_length, signing_key)) {
        goto cleanup;
    }
    /* Rust parses the expiry and signs its canonical decimal form. */
    message_length = snprintf(message, sizeof(message), "%.*s.%lld",
                              (int)(first_dot - cookie), cookie, expires);
    if (message_length < 0 || (size_t)message_length >= sizeof(message) ||
        !vr_crypto_hmac_sha256(signing_key, sizeof(signing_key),
                                (const unsigned char *)message, (size_t)message_length, expected_mac)) {
        goto cleanup;
    }
    valid = vr_crypto_constant_time_equal(expected_mac, received_mac,
                                          sizeof(expected_mac));

cleanup:
    vr_crypto_clear(secret_digest, sizeof(secret_digest));
    vr_crypto_clear(signing_key, sizeof(signing_key));
    vr_crypto_clear(expected_mac, sizeof(expected_mac));
    vr_crypto_clear(received_mac, sizeof(received_mac));
    vr_crypto_clear(signing_input, sizeof(signing_input));
    vr_crypto_clear(message, sizeof(message));
    vr_crypto_clear(cookie, sizeof(cookie));
    return valid;
}

static bool constant_time_equal(const char *left, const char *right) {
    const size_t left_length = left == NULL ? 0U : strlen(left);
    const size_t right_length = right == NULL ? 0U : strlen(right);
    return left_length == right_length && left_length > 0U &&
           vr_crypto_constant_time_equal((const unsigned char *)left,
                                         (const unsigned char *)right,
                                         left_length);
}

bool vr_auth_request_authorized(vr_db_pool *database, const vr_config *config,
                                const char *authorization_header,
                                const char *internal_token_header,
                                const char *cookie_header,
                                vr_error *error) {
    const char *candidate = authorization_header;
    char password_hash[VR_AUTH_HASH_CAPACITY];

    if (config == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "auth config is required");
        return false;
    }
    if (constant_time_equal(config->internal_token, internal_token_header)) {
        vr_error_clear(error);
        return true;
    }
    if (candidate != NULL && strncmp(candidate, "Bearer ", 7U) == 0) {
        candidate += 7U;
    }
    if (constant_time_equal(config->internal_token, candidate)) {
        vr_error_clear(error);
        return true;
    }
    {
        char admin_cookie[VR_AUTH_COOKIE_CAPACITY];
        if (!cookie_value(cookie_header, admin_cookie)) {
            vr_error_clear(error);
            return false;
        }
        vr_crypto_clear(admin_cookie, sizeof(admin_cookie));
    }
    if (config->legacy_internal_secret == NULL ||
        !vr_auth_load_admin_password_hash(database, password_hash, sizeof(password_hash), error)) {
        return false;
    }
    vr_error_clear(error);
    const bool valid = vr_auth_admin_cookie_valid(config->legacy_internal_secret,
                                                 password_hash, cookie_header);
    vr_crypto_clear(password_hash, sizeof(password_hash));
    return valid;
}

bool vr_auth_internal_service_token(const vr_config *config, char *output,
                                    size_t output_capacity, vr_error *error) {
    static const char label[] = "videoroll-internal-service:v1";
    char secret[512];
    unsigned char digest[32];
    if (output == NULL || output_capacity < 68U ||
        !vr_config_internal_service_secret(config, secret, sizeof(secret), error)) {
        return false;
    }
    if (!vr_crypto_hmac_sha256((const unsigned char *)secret, strlen(secret),
                               (const unsigned char *)label, sizeof(label) - 1U,
                               digest) ||
        !hex_encode(digest, sizeof(digest), output + 3U, output_capacity - 3U)) {
        vr_crypto_clear(secret, sizeof(secret));
        vr_crypto_clear(digest, sizeof(digest));
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to derive internal service token");
        return false;
    }
    memcpy(output, "v1.", 3U);
    vr_crypto_clear(secret, sizeof(secret));
    vr_crypto_clear(digest, sizeof(digest));
    vr_error_clear(error);
    return true;
}

bool vr_auth_password_hash_verify(const char *password, size_t password_length,
                                  const char *encoded_hash) {
    static const char prefix[] = "pbkdf2_sha256$";
    const char *separator_one;
    const char *separator_two;
    const char *salt_text;
    const char *digest_text;
    char iterations_text[24] = {0};
    char *end = NULL;
    unsigned long iterations;
    unsigned char salt[(VR_AUTH_HASH_CAPACITY / 4U) * 3U] = {0};
    unsigned char expected[32] = {0};
    unsigned char actual[32] = {0};
    size_t salt_length = 0U;
    size_t expected_length = 0U;
    size_t iterations_length;
    bool valid = false;

    if (password == NULL || password_length == 0U || encoded_hash == NULL ||
        strlen(encoded_hash) >= VR_AUTH_HASH_CAPACITY ||
        strncmp(encoded_hash, prefix, sizeof(prefix) - 1U) != 0) return false;
    separator_one = strchr(encoded_hash + sizeof(prefix) - 1U, '$');
    if (separator_one == NULL) return false;
    separator_two = strchr(separator_one + 1U, '$');
    if (separator_two == NULL || strchr(separator_two + 1U, '$') != NULL) return false;
    iterations_length = (size_t)(separator_one - (encoded_hash + sizeof(prefix) - 1U));
    if (iterations_length == 0U || iterations_length >= sizeof(iterations_text)) return false;
    memcpy(iterations_text, encoded_hash + sizeof(prefix) - 1U, iterations_length);
    const char *digits = iterations_text + (iterations_text[0] == '+');
    if (*digits == '\0' || strspn(digits, "0123456789") != strlen(digits)) goto done;
    errno = 0;
    iterations = strtoul(iterations_text, &end, 10);
    if (errno != 0 || end == iterations_text || *end != '\0' ||
        iterations < 1UL || iterations > 2000000UL) goto done;
    salt_text = separator_one + 1U;
    digest_text = separator_two + 1U;
    if (!vr_crypto_base64url_decode(salt_text, (size_t)(separator_two - salt_text),
                                    salt, sizeof(salt), &salt_length) || salt_length == 0U ||
        !vr_crypto_base64url_decode(digest_text, strlen(digest_text), expected,
                                    sizeof(expected), &expected_length) ||
        expected_length != sizeof(expected) ||
        !vr_crypto_pbkdf2_sha256(password, password_length, salt, salt_length,
                                 (uint32_t)iterations, actual, sizeof(actual))) goto done;
    valid = vr_crypto_constant_time_equal(actual, expected, sizeof(expected));
done:
    vr_crypto_clear(salt, sizeof(salt));
    vr_crypto_clear(expected, sizeof(expected));
    vr_crypto_clear(actual, sizeof(actual));
    vr_crypto_clear(iterations_text, sizeof(iterations_text));
    return valid;
}
