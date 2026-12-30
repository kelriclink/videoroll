#ifndef VIDEOROLL_SAU_CANONICAL_POLICY_H
#define VIDEOROLL_SAU_CANONICAL_POLICY_H
#include <stdbool.h>
#include <stddef.h>
/* Canonical subset. Unsupported numeric lexemes never produce a value.
 * Caller owns and must clear credentials. */
typedef enum {
    VR_SAU_CANONICAL_OK=0, VR_SAU_CANONICAL_REJECTED,
    VR_SAU_CANONICAL_UNSUPPORTED_NUMBER, VR_SAU_CANONICAL_RESOURCE_LIMIT
} vr_sau_canonical_result;
/* The caller clears length+1 bytes before freeing the owned secret. */
vr_sau_canonical_result vr_sau_import_secret_checked(const unsigned char *,size_t,char **,size_t *,const char **);
/* Native cookie import supports finite JSON decimals and exponents. */
vr_sau_canonical_result vr_sau_native_import_secret(const unsigned char *,size_t,char **,size_t *,const char **);
vr_sau_canonical_result vr_sau_canonical_compare(const unsigned char *left,size_t left_len,
    const unsigned char *right,size_t right_len,bool *equal);
/* Synthetic test fingerprint only, not an account identity or dedupe key. */
vr_sau_canonical_result vr_sau_canonical_test_digest(const unsigned char *raw,size_t length,
    unsigned char digest[32],size_t *canonical_length);
#endif
