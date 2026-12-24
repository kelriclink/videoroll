#ifndef VIDEOROLL_SUBTITLE_ASR_SUCCESS_H
#define VIDEOROLL_SUBTITLE_ASR_SUCCESS_H
#include "videoroll/subtitle_asr_test.h"
#include <stdint.h>

/* Dormant pure provider-success response core. The caller supplies an
 * injected successful provider JSON body and elapsed time, NOT audio or
 * transport/account settings. 200 returns an owned original DTO.
 * 503 holds non-success envelopes, malformed/unqualified JSON or bounds;
 * 400 invalid core input; 500 allocation failure. No error-provider
 * response text or real HTTP/model execution claimed. */
int vr_subtitle_asr_success(vr_asr_test_kind kind, const char *body,
                             size_t length, uint64_t elapsed_ms,
                             char **response);
#endif
