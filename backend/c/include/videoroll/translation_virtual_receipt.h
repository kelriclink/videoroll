#ifndef VR_TRANSLATION_VIRTUAL_RECEIPT_H
#define VR_TRANSLATION_VIRTUAL_RECEIPT_H
#include <stdbool.h>
#include <stdint.h>
#include <yyjson.h>
/* Fixture only: all values are classified inert markers, never actual
 * request, response, telemetry persistence, timing, model or transport. */
typedef struct {
    uint64_t outcome, status, content_marker, usage_marker;
    uint64_t elapsed_high, elapsed_low;
    bool raw_mode, save_ok;
} vr_translation_virtual_input;
/* Returns false for unqualified fixtures or allocation failure. */
bool vr_translation_virtual_receipt(const vr_translation_virtual_input *in,
                                    yyjson_mut_doc **out);
#endif
