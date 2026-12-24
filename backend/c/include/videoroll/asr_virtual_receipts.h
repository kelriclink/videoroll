#ifndef VIDEOROLL_ASR_VIRTUAL_RECEIPTS_H
#define VIDEOROLL_ASR_VIRTUAL_RECEIPTS_H

#include "videoroll/subtitle_asr_test.h"
#include <stdint.h>

/* Test-only post-qualified markers. No actual response, request, audio,
 * account, provider, model, credential, clock or I/O. */
typedef enum {VR_AVR_RENDERED_ERROR, VR_AVR_HTTP} vr_avr_kind;
typedef enum {
    VR_AVR_NONE, VR_AVR_MALFORMED, VR_AVR_SCALAR, VR_AVR_SEGMENTS,
    VR_AVR_EMPTY, VR_AVR_WORDS, VR_AVR_TEXT, VR_AVR_CF_FALSE_ABSENT,
    VR_AVR_CF_FALSE_NULL, VR_AVR_CF_FALSE_ARRAY, VR_AVR_CF_FALSE_OBJECT,
    VR_AVR_CF_FALSE_STRING, VR_AVR_CF_ZERO_RESULT, VR_AVR_CF_STRING_RESULT,
    VR_AVR_CF_RESULT_LIST, VR_AVR_TEXT_READ_ERROR, VR_AVR_TEXT_EMPTY,
    VR_AVR_TEXT_499, VR_AVR_TEXT_500, VR_AVR_TEXT_501
} vr_avr_body;

typedef struct {
    vr_avr_kind kind;
    uint64_t status;
    vr_avr_body body;
} vr_avr_event;

typedef struct {
    size_t consumed;
    char *body; /* owned original synthetic DTO on success */
} vr_avr_result;

/* True means a terminal virtual receipt, never network connectivity.
 * Every qualified diagnostic DTO is HTTP200; false is a conservative hold. */
bool vr_asr_virtual_receipts(vr_asr_test_kind mode, uint64_t elapsed_hi,
                              uint64_t elapsed_lo, const vr_avr_event *events,
                              size_t count, vr_avr_result *out);
#endif
