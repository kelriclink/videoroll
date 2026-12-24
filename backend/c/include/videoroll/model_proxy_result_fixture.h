#ifndef VIDEOROLL_MODEL_PROXY_RESULT_FIXTURE_H
#define VIDEOROLL_MODEL_PROXY_RESULT_FIXTURE_H

#include <stdbool.h>
#include <stdint.h>

/* Test-only post-qualified marker vocabulary, never URLs, credentials,
 * configuration or transport. The marker states stand for Rust trim results. */
typedef enum {
    VR_MPR_ABSENT, VR_MPR_EMPTY, VR_MPR_WHITESPACE,
    VR_MPR_MARKER, VR_MPR_PADDED_MARKER
} vr_mpr_marker;
typedef enum {
    VR_MPR_SAVED_EMPTY, VR_MPR_SAVED_MARKER, VR_MPR_SAVED_PADDED_MARKER
} vr_mpr_saved;
typedef enum {
    VR_MPR_HTTP_RESPONSE, VR_MPR_ERROR, VR_MPR_EMPTY_ERROR
} vr_mpr_outcome;

typedef struct {
    vr_mpr_marker url, request_proxy;
    vr_mpr_saved saved_proxy;
    bool host_qualified;
    vr_mpr_outcome outcome;
    uint64_t status, elapsed_hi, elapsed_lo;
} vr_mpr_input;

typedef struct {
    bool ok, has_status;
    const char *url, *used_proxy, *error;
    uint16_t status;
    uint64_t elapsed_ms;
} vr_mpr_result;

/* Pure projection into borrowed static fictional strings. Returns false
 * for an unqualified specimen; output is then zeroed. No I/O or live caller. */
bool vr_model_proxy_result_fixture(const vr_mpr_input *input, vr_mpr_result *out);

#endif
