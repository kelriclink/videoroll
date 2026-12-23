#ifndef VIDEOROLL_SAU_CANONICAL_POLICY_H
#define VIDEOROLL_SAU_CANONICAL_POLICY_H
#include <stdbool.h>
#include <stddef.h>
/* Dormant synthetic-only canonical subset. Unsupported numeric lexemes never
 * produce a digest or equality result. Caller owns and must clear input. */
typedef enum {
    VR_SAU_CANONICAL_OK=0, VR_SAU_CANONICAL_REJECTED,
    VR_SAU_CANONICAL_UNSUPPORTED_NUMBER, VR_SAU_CANONICAL_RESOURCE_LIMIT
} vr_sau_canonical_result;
vr_sau_canonical_result vr_sau_canonical_compare(const unsigned char *left,size_t left_len,
    const unsigned char *right,size_t right_len,bool *equal);
/* Synthetic test fingerprint only, not an account identity or dedupe key. */
vr_sau_canonical_result vr_sau_canonical_test_digest(const unsigned char *raw,size_t length,
    unsigned char digest[32],size_t *canonical_length);
#endif
