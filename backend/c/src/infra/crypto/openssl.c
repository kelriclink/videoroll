#include "videoroll/crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int base64url_value(unsigned char byte) {
    if (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') {
        return (int)(byte - (unsigned char)'A');
    }
    if (byte >= (unsigned char)'a' && byte <= (unsigned char)'z') {
        return (int)(byte - (unsigned char)'a') + 26;
    }
    if (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') {
        return (int)(byte - (unsigned char)'0') + 52;
    }
    if (byte == (unsigned char)'-') return 62;
    if (byte == (unsigned char)'_') return 63;
    return -1;
}

bool vr_crypto_hmac_sha256(const unsigned char *key, size_t key_length,
                           const unsigned char *message, size_t message_length,
                           unsigned char output[32]) {
    static const unsigned char empty_message = 0U;
    unsigned int output_length = 0U;
    if (key == NULL || output == NULL || (message == NULL && message_length != 0U) ||
        key_length > (size_t)INT_MAX) {
        return false;
    }
    if (message == NULL) {
        message = &empty_message;
    }
    return HMAC(EVP_sha256(), key, (int)key_length, message, message_length,
                output, &output_length) != NULL && output_length == 32U;
}

bool vr_crypto_sha256(const unsigned char *input, size_t input_length,
                      unsigned char output[32]) {
    static const unsigned char empty_input = 0U;
    unsigned int output_length = 0U;
    if (output == NULL || (input == NULL && input_length != 0U)) {
        return false;
    }
    if (input == NULL) {
        input = &empty_input;
    }
    return EVP_Digest(input, input_length, output, &output_length,
                      EVP_sha256(), NULL) == 1 && output_length == 32U;
}

bool vr_crypto_base64url_decode(const char *input, size_t input_length,
                                unsigned char *output, size_t output_capacity,
                                size_t *output_length) {
    char *encoded;
    unsigned char *decoded;
    size_t padded_length;
    size_t padding;
    size_t decoded_capacity;
    size_t index;
    int decoded_length;

    if (output_length == NULL || (input == NULL && input_length != 0U) ||
        (output == NULL && output_capacity != 0U) || input_length % 4U == 1U ||
        input_length > (size_t)INT_MAX - 3U) {
        return false;
    }
    *output_length = 0U;
    if (input_length == 0U) {
        return true;
    }
    padded_length = (input_length + 3U) & ~(size_t)3U;
    padding = padded_length - input_length;
    decoded_capacity = (padded_length / 4U) * 3U;
    if (decoded_capacity < padding || decoded_capacity > (size_t)INT_MAX) {
        return false;
    }
    encoded = malloc(padded_length + 1U);
    decoded = malloc(decoded_capacity);
    if (encoded == NULL || decoded == NULL) {
        free(encoded);
        free(decoded);
        return false;
    }
    for (index = 0U; index < input_length; ++index) {
        const unsigned char byte = (unsigned char)input[index];
        const int value = base64url_value(byte);
        if (value < 0 || (index + 1U == input_length && input_length % 4U == 2U &&
                          (value & 0x0f) != 0) ||
            (index + 1U == input_length && input_length % 4U == 3U &&
             (value & 0x03) != 0)) {
            free(encoded);
            free(decoded);
            return false;
        }
        if ((byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
            (byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
            (byte >= (unsigned char)'0' && byte <= (unsigned char)'9')) {
            encoded[index] = (char)byte;
        } else if (byte == (unsigned char)'-') {
            encoded[index] = '+';
        } else if (byte == (unsigned char)'_') {
            encoded[index] = '/';
        } else {
            free(encoded);
            free(decoded);
            return false;
        }
    }
    while (index < padded_length) {
        encoded[index++] = '=';
    }
    encoded[padded_length] = '\0';
    decoded_length = EVP_DecodeBlock(decoded, (const unsigned char *)encoded,
                                     (int)padded_length);
    vr_crypto_clear(encoded, padded_length + 1U);
    free(encoded);
    if (decoded_length < 0 || (size_t)decoded_length < padding) {
        vr_crypto_clear(decoded, decoded_capacity);
        free(decoded);
        return false;
    }
    *output_length = (size_t)decoded_length - padding;
    if (*output_length > output_capacity) {
        vr_crypto_clear(decoded, decoded_capacity);
        free(decoded);
        *output_length = 0U;
        return false;
    }
    if (*output_length != 0U) {
        memcpy(output, decoded, *output_length);
    }
    vr_crypto_clear(decoded, decoded_capacity);
    free(decoded);
    return true;
}

bool vr_crypto_base64url_encode(const unsigned char *input, size_t input_length,
                                char *output, size_t output_capacity,
                                size_t *output_length) {
    char *encoded;
    int encoded_length;
    size_t length;
    size_t padding;
    size_t index;
    if (output_length == NULL || output == NULL ||
        (input == NULL && input_length != 0U) || input_length > (size_t)INT_MAX ||
        input_length > (SIZE_MAX / 4U) * 3U) {
        return false;
    }
    *output_length = 0U;
    length = ((input_length + 2U) / 3U) * 4U;
    padding = input_length % 3U == 0U ? 0U : 3U - input_length % 3U;
    if (length > (size_t)INT_MAX || length < padding || length - padding + 1U > output_capacity) {
        return false;
    }
    if (input_length == 0U) {
        output[0] = '\0';
        return true;
    }
    encoded = malloc(length + 1U);
    if (encoded == NULL) {
        return false;
    }
    encoded_length = EVP_EncodeBlock((unsigned char *)encoded, input, (int)input_length);
    if (encoded_length < 0 || (size_t)encoded_length != length) {
        vr_crypto_clear(encoded, length + 1U);
        free(encoded);
        return false;
    }
    for (index = 0U; index < length - padding; ++index) {
        if (encoded[index] == '+') {
            output[index] = '-';
        } else if (encoded[index] == '/') {
            output[index] = '_';
        } else {
            output[index] = encoded[index];
        }
    }
    output[length - padding] = '\0';
    *output_length = length - padding;
    vr_crypto_clear(encoded, length + 1U);
    free(encoded);
    return true;
}

bool vr_crypto_random_bytes(unsigned char *output, size_t output_length) {
    if (output == NULL || output_length == 0U || output_length > (size_t)INT_MAX) {
        return false;
    }
    return RAND_bytes(output, (int)output_length) == 1;
}

bool vr_crypto_pbkdf2_sha256(const char *password, size_t password_length,
                             const unsigned char *salt, size_t salt_length,
                             uint32_t iterations, unsigned char *output,
                             size_t output_length) {
    if ((password == NULL && password_length != 0U) || salt == NULL || output == NULL ||
        password_length > (size_t)INT_MAX || salt_length > (size_t)INT_MAX ||
        output_length > (size_t)INT_MAX || iterations == 0U || iterations > (uint32_t)INT_MAX) {
        return false;
    }
    return PKCS5_PBKDF2_HMAC(password, (int)password_length, salt, (int)salt_length,
                             (int)iterations, EVP_sha256(), (int)output_length,
                             output) == 1;
}

bool vr_crypto_constant_time_equal(const unsigned char *left,
                                   const unsigned char *right, size_t length) {
    if (length == 0U) {
        return true;
    }
    if (left == NULL || right == NULL) {
        return false;
    }
    return CRYPTO_memcmp(left, right, length) == 0;
}

void vr_crypto_clear(void *memory, size_t length) {
    if (memory != NULL && length != 0U) {
        OPENSSL_cleanse(memory, length);
    }
}
