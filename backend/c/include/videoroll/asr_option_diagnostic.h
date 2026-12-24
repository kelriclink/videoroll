#ifndef VIDEOROLL_ASR_OPTION_DIAGNOSTIC_H
#define VIDEOROLL_ASR_OPTION_DIAGNOSTIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Fixed synthetic scalar marker vocabulary. No actual configuration,
 * model, provider, request, multipart form, audio, credentials or I/O. */
typedef enum {
    VR_AOD_ABSENT, VR_AOD_NULL, VR_AOD_FALSE, VR_AOD_TRUE,
    VR_AOD_0, VR_AOD_0F, VR_AOD_NEG_0F, VR_AOD_1, VR_AOD_1F,
    VR_AOD_32, VR_AOD_50, VR_AOD_400, VR_AOD_2000, VR_AOD_5000,
    VR_AOD_POINT_1, VR_AOD_POINT_5, VR_AOD_POINT_95, VR_AOD_1_5,
    VR_AOD_10, VR_AOD_500, VR_AOD_30, VR_AOD_33, VR_AOD_POINT_05,
    VR_AOD_1_01, VR_AOD_49, VR_AOD_5001, VR_AOD_2001, VR_AOD_31,
    VR_AOD_9, VR_AOD_501, VR_AOD_EMPTY_STRING, VR_AOD_MARKER_STRING,
    VR_AOD_OBJECT, VR_AOD_ARRAY, VR_AOD_NEG_1, VR_AOD_NEG_1F,
    VR_AOD_MARKER_COUNT
} vr_aod_marker;

typedef enum {
    VR_AOD_TYPED_EXTERNAL, VR_AOD_HELPER_ONLY, VR_AOD_NONEXTERNAL, VR_AOD_MINIMAL
} vr_aod_mode;

/* Marker order: batch, vad bool, vad threshold, min silence, pad,
 * condition bool, max segment seconds, max segment chars. Stored values
 * are already-projected markers for the first six, never raw settings. */
typedef struct {
    vr_aod_mode mode;
    vr_aod_marker supplied[8], stored[6];
} vr_aod_input;

typedef struct {
    const char *label, *value;
} vr_aod_pair;

typedef struct {
    const char *scope;
    char error[128];
    size_t count;
    vr_aod_pair pairs[14];
} vr_aod_result;

/* True only for a qualified diagnostic; no actual HTTP response/form.
 * Strings in pairs are borrowed static marker text. */
bool vr_asr_option_diagnostic(const vr_aod_input *input, vr_aod_result *out);
#endif
