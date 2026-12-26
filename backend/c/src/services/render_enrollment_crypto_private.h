#ifndef VR_RENDER_ENROLLMENT_CRYPTO_PRIVATE_H
#define VR_RENDER_ENROLLMENT_CRYPTO_PRIVATE_H
#include "videoroll/crypto.h"
#include "videoroll/error.h"
#include <string.h>
/* Original shared RenderWorker UUID/token/hash implementation, unchanged. */
static void bytes_to_hex(const unsigned char *bytes, size_t byte_count,
                         char *output) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    for (index = 0U; index < byte_count; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[byte_count * 2U] = '\0';
}

static bool random_uuid_text(char output[37], vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t input_index;
    size_t output_index = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "secure random generation failed");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (input_index = 0U; input_index < sizeof(bytes); ++input_index) {
        if (input_index == 4U || input_index == 6U || input_index == 8U ||
            input_index == 10U) {
            output[output_index++] = '-';
        }
        output[output_index++] = digits[bytes[input_index] >> 4U];
        output[output_index++] = digits[bytes[input_index] & 0x0fU];
    }
    output[output_index] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool enrollment_token(bool native, char token[69], char hash[65],
                             vr_error *error) {
    unsigned char random[32];
    unsigned char digest[32];
    const size_t prefix_length = native ? 0U : 4U;
    bool succeeded = false;
    if (!vr_crypto_random_bytes(random, sizeof(random))) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "secure random generation failed");
        goto done;
    }
    /* Rust joins two UUID v4 values without dashes for the enrollment token. */
    random[6] = (unsigned char)((random[6] & 0x0fU) | 0x40U);
    random[8] = (unsigned char)((random[8] & 0x3fU) | 0x80U);
    random[22] = (unsigned char)((random[22] & 0x0fU) | 0x40U);
    random[24] = (unsigned char)((random[24] & 0x3fU) | 0x80U);
    if (!native) memcpy(token, "vre_", 4U);
    bytes_to_hex(random, sizeof(random), token + prefix_length);
    if (!vr_crypto_sha256((const unsigned char *)token,
                          prefix_length + 64U, digest)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to hash render enrollment token");
        goto done;
    }
    bytes_to_hex(digest, sizeof(digest), hash);
    succeeded = true;
done:
    vr_crypto_clear(random, sizeof(random));
    vr_crypto_clear(digest, sizeof(digest));
    return succeeded;
}
#endif
