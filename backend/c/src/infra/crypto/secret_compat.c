#define _GNU_SOURCE

#include "videoroll/secret_compat.h"

#include "videoroll/crypto.h"

#include <openssl/evp.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VR_SECRET_MAX_BYTES (1024U * 1024U)
#define VR_SECRET_MAX_ENCODED (2U * 1024U * 1024U)

typedef struct {
    size_t start;
    size_t end;
} vr_secret_span;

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

static bool valid_utf8(const char *text, size_t length) {
    size_t cursor = 0U;
    while (cursor < length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, length - cursor,
                         &width, &codepoint)) return false;
        cursor += width;
    }
    return true;
}

static bool unicode_whitespace(uint32_t codepoint) {
    return (codepoint >= 0x09U && codepoint <= 0x0DU) || codepoint == 0x20U ||
           codepoint == 0x85U || codepoint == 0xA0U || codepoint == 0x1680U ||
           (codepoint >= 0x2000U && codepoint <= 0x200AU) ||
           codepoint == 0x2028U || codepoint == 0x2029U || codepoint == 0x202FU ||
           codepoint == 0x205FU || codepoint == 0x3000U;
}

static bool trim_span(const char *text, size_t length, vr_secret_span *span) {
    size_t cursor = 0U;
    size_t first = length;
    size_t end = 0U;
    while (cursor < length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, length - cursor,
                         &width, &codepoint)) return false;
        if (!unicode_whitespace(codepoint)) {
            if (first == length) first = cursor;
            end = cursor + width;
        }
        cursor += width;
    }
    span->start = first == length ? 0U : first;
    span->end = first == length ? 0U : end;
    return true;
}

static void unavailable(vr_error *error) {
    vr_error_set(error, VR_ERROR_UNAVAILABLE,
                 "legacy credential cannot be recovered with the configured key");
}

static bool decode_urlsafe(const char *input, size_t input_length,
                           unsigned char **output, size_t *output_length) {
    size_t data_length = input_length;
    size_t padding = 0U;
    size_t capacity;
    size_t decoded_length = 0U;
    unsigned char *decoded;
    if (input == NULL || output == NULL || output_length == NULL) return false;
    *output = NULL;
    *output_length = 0U;
    while (data_length > 0U && input[data_length - 1U] == '=') {
        --data_length;
        ++padding;
    }
    /* Preserve the deployed C reader's unpadded compatibility. Rust's
     * canonical URL_SAFE requires padding; both authenticate the same bytes. */
    if (padding > 2U || (padding != 0U && input_length % 4U != 0U) ||
        (padding == 1U && data_length % 4U != 3U) ||
        (padding == 2U && data_length % 4U != 2U) || data_length % 4U == 1U) return false;
    capacity = (data_length / 4U + (data_length % 4U != 0U)) * 3U;
    decoded = malloc(capacity == 0U ? 1U : capacity);
    if (decoded == NULL) return false;
    if (!vr_crypto_base64url_decode(input, data_length, decoded, capacity,
                                    &decoded_length)) {
        free(decoded);
        return false;
    }
    *output = decoded;
    *output_length = decoded_length;
    return true;
}

/* Rust Path equality ignores redundant slashes and interior dot components;
 * it does not resolve '..' or symlinks. Match its forbidden fallback path. */
static bool is_root_fallback(const char *path) {
    const char *const components[] = {"secrets", "fernet.key"};
    size_t found = 0U;
    for (const char *p = path; *p;) {
        if (*p == '/') { ++p; continue; }
        const size_t length = strcspn(p, "/");
        if (!(length == 1U && *p == '.')) {
            if (found >= sizeof(components) / sizeof(components[0]) ||
                length != strlen(components[found]) || memcmp(p, components[found], length) != 0) return false;
            ++found;
        }
        p += length;
    }
    return found == sizeof(components) / sizeof(components[0]);
}

static bool read_fernet_key(unsigned char output[32], vr_error *error) {
    const char *configured = getenv("VIDEOROLL_FERNET_KEY_PATH");
    const char *data_root = getenv("VIDEOROLL_DATA_ROOT");
    char path[PATH_MAX];
    char encoded[130];
    unsigned char *decoded = NULL;
    size_t decoded_length = 0U;
    size_t received = 0U;
    struct stat status;
    int descriptor = -1;
    bool succeeded = false;

    if (configured != NULL && configured[0] != '\0') {
        if (strlen(configured) >= sizeof(path)) goto done;
        memcpy(path, configured, strlen(configured) + 1U);
    } else {
        int written;
        if (data_root == NULL || data_root[0] == '\0') goto done;
        written = snprintf(path, sizeof(path), "%s%ssecrets/fernet.key", data_root,
                           data_root[strlen(data_root) - 1U] == '/' ? "" : "/");
        if (written < 0 || (size_t)written >= sizeof(path)) goto done;
    }
    if (path[0] != '/' || is_root_fallback(path)) goto done;
    descriptor = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0 || fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size < 0 || status.st_size > 128 || (status.st_mode & 077U) != 0U ||
        status.st_nlink != 1 || status.st_uid != geteuid()) goto done;
    while (received < sizeof(encoded) - 1U) {
        ssize_t amount = read(descriptor, encoded + received,
                              sizeof(encoded) - 1U - received);
        if (amount < 0 && errno == EINTR) continue;
        if (amount < 0) goto done;
        if (amount == 0) break;
        received += (size_t)amount;
    }
    if (received == sizeof(encoded) - 1U) {
        unsigned char extra;
        ssize_t amount;
        do {
            amount = read(descriptor, &extra, 1U);
        } while (amount < 0 && errno == EINTR);
        if (amount != 0) goto done;
    }
    encoded[received] = '\0';
    {
        vr_secret_span span;
        if (!trim_span(encoded, received, &span) || span.end - span.start > 128U ||
            !decode_urlsafe(encoded + span.start, span.end - span.start,
                            &decoded, &decoded_length) || decoded_length != 32U) goto done;
    }
    memcpy(output, decoded, 32U);
    succeeded = true;

done:
    if (descriptor >= 0) (void)close(descriptor);
    vr_crypto_clear(encoded, sizeof(encoded));
    if (decoded != NULL) {
        vr_crypto_clear(decoded, decoded_length);
        free(decoded);
    }
    if (!succeeded) unavailable(error);
    return succeeded;
}

static bool decrypt_fernet(const char *token, size_t token_length,
                           char **plain, size_t *plain_length,
                           vr_error *error) {
    unsigned char key[32] = {0};
    unsigned char *data = NULL;
    unsigned char tag[32] = {0};
    unsigned char *output = NULL;
    size_t data_length = 0U;
    size_t ciphertext_length = 0U;
    size_t end;
    int first = 0;
    int last = 0;
    EVP_CIPHER_CTX *context = NULL;
    bool succeeded = false;

    if (!decode_urlsafe(token, token_length, &data, &data_length) ||
        data_length < 73U || data[0] != 0x80U || (data_length - 57U) % 16U != 0U) {
        goto done;
    }
    end = data_length - 32U;
    ciphertext_length = end - 25U;
    if (ciphertext_length > VR_SECRET_MAX_BYTES + 16U ||
        !read_fernet_key(key, error) ||
        !vr_crypto_hmac_sha256(key, 16U, data, end, tag) ||
        !vr_crypto_constant_time_equal(tag, data + end, sizeof(tag))) {
        goto done;
    }
    context = EVP_CIPHER_CTX_new();
    output = malloc(ciphertext_length + 17U);
    if (context == NULL || output == NULL ||
        EVP_DecryptInit_ex(context, EVP_aes_128_cbc(), NULL, key + 16U, data + 9U) != 1 ||
        ciphertext_length > (size_t)INT_MAX) goto done;
    if (EVP_DecryptUpdate(context, output, &first, data + 25U,
                          (int)ciphertext_length) != 1 || first < 0 ||
        (size_t)first > ciphertext_length) goto done;
    if (EVP_DecryptFinal_ex(context, output + (size_t)first, &last) != 1 ||
        last < 0 || last > 16 ||
        (size_t)first + (size_t)last > VR_SECRET_MAX_BYTES) goto done;
    *plain_length = (size_t)first + (size_t)last;
    if (!valid_utf8((const char *)output, *plain_length)) goto done;
    /* Match Rust's Option<String>: decrypted empty text is no credential. */
    if (*plain_length == 0U) {
        succeeded = true;
        goto done;
    }
    output[*plain_length] = '\0';
    *plain = (char *)output;
    output = NULL;
    succeeded = true;

done:
    if (context != NULL) EVP_CIPHER_CTX_free(context);
    if (data != NULL) {
        vr_crypto_clear(data, data_length);
        free(data);
    }
    if (output != NULL) {
        vr_crypto_clear(output, ciphertext_length + 17U);
        free(output);
    }
    vr_crypto_clear(key, sizeof(key));
    vr_crypto_clear(tag, sizeof(tag));
    if (!succeeded) *plain_length = 0U;
    if (!succeeded && error != NULL && error->code == VR_ERROR_NONE) unavailable(error);
    return succeeded;
}

bool vr_secret_compat_decode(const char *encoded, size_t encoded_length,
                             char **plain, size_t *plain_length,
                             vr_error *error) {
    static const char prefix[] = "dbplain:v1:";
    vr_secret_span span;
    const char *value;
    size_t value_length;
    char *copy;
    if (encoded == NULL || plain == NULL || plain_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid credential decode arguments");
        return false;
    }
    *plain = NULL;
    *plain_length = 0U;
    vr_error_clear(error);
    if (!trim_span(encoded, encoded_length, &span)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "stored credential is not valid UTF-8");
        return false;
    }
    value = encoded + span.start;
    value_length = span.end - span.start;
    if (value_length > VR_SECRET_MAX_ENCODED) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "stored credential is oversized");
        return false;
    }
    if (value_length == 0U) return true;
    if (value_length >= 5U && memcmp(value, "gAAAA", 5U) == 0) {
        return decrypt_fernet(value, value_length, plain, plain_length, error);
    }
    if (value_length >= sizeof(prefix) - 1U &&
        memcmp(value, prefix, sizeof(prefix) - 1U) == 0) {
        value += sizeof(prefix) - 1U;
        value_length -= sizeof(prefix) - 1U;
    }
    if (value_length > VR_SECRET_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "stored credential is oversized");
        return false;
    }
    if (value_length == 0U) return true;
    if (!valid_utf8(value, value_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "stored credential is not valid UTF-8");
        return false;
    }
    copy = malloc(value_length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to decode stored credential");
        return false;
    }
    memcpy(copy, value, value_length);
    copy[value_length] = '\0';
    *plain = copy;
    *plain_length = value_length;
    return true;
}

bool vr_secret_compat_encode(const char *plain, size_t plain_length,
                             char **encoded, size_t *encoded_length,
                             vr_error *error) {
    static const char prefix[] = "dbplain:v1:";
    vr_secret_span span;
    size_t value_length;
    char *copy;
    if (plain == NULL || encoded == NULL || encoded_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid credential encode arguments");
        return false;
    }
    *encoded = NULL;
    *encoded_length = 0U;
    vr_error_clear(error);
    if (!trim_span(plain, plain_length, &span)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "credential is not valid UTF-8");
        return false;
    }
    value_length = span.end - span.start;
    if (value_length > VR_SECRET_MAX_BYTES ||
        value_length > SIZE_MAX - sizeof(prefix)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "credential is oversized");
        return false;
    }
    if (value_length == 0U) {
        copy = calloc(1U, 1U);
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to encode credential");
            return false;
        }
        *encoded = copy;
        return true;
    }
    copy = malloc((sizeof(prefix) - 1U) + value_length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to encode credential");
        return false;
    }
    memcpy(copy, prefix, sizeof(prefix) - 1U);
    memcpy(copy + sizeof(prefix) - 1U, plain + span.start, value_length);
    copy[(sizeof(prefix) - 1U) + value_length] = '\0';
    *encoded = copy;
    *encoded_length = (sizeof(prefix) - 1U) + value_length;
    return true;
}

void vr_secret_compat_free(char *secret, size_t secret_length) {
    if (secret != NULL) {
        vr_crypto_clear(secret, secret_length);
        free(secret);
    }
}
