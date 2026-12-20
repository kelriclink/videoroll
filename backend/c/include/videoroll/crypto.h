#ifndef VIDEOROLL_CRYPTO_H
#define VIDEOROLL_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool vr_crypto_hmac_sha256(const unsigned char *key, size_t key_length,
                           const unsigned char *message, size_t message_length,
                           unsigned char output[32]);
bool vr_crypto_sha256(const unsigned char *input, size_t input_length,
                      unsigned char output[32]);
bool vr_crypto_base64url_decode(const char *input, size_t input_length,
                                unsigned char *output, size_t output_capacity,
                                size_t *output_length);
bool vr_crypto_base64url_encode(const unsigned char *input, size_t input_length,
                                char *output, size_t output_capacity,
                                size_t *output_length);
bool vr_crypto_random_bytes(unsigned char *output, size_t output_length);
bool vr_crypto_pbkdf2_sha256(const char *password, size_t password_length,
                             const unsigned char *salt, size_t salt_length,
                             uint32_t iterations, unsigned char *output,
                             size_t output_length);
bool vr_crypto_constant_time_equal(const unsigned char *left,
                                   const unsigned char *right, size_t length);
void vr_crypto_clear(void *memory, size_t length);

#endif
