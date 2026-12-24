#ifndef VIDEOROLL_EMBEDDING_VIRTUAL_RECEIPTS_H
#define VIDEOROLL_EMBEDDING_VIRTUAL_RECEIPTS_H

#include "videoroll/subtitle_embedding_vector.h"
#include <stdint.h>

/* Dormant post-qualification fixture: fixed fictional outcomes only.
 * No actual provider, request, endpoint, key, sleeping, clock or I/O. */
typedef enum {
    VR_EVR_NON_TIMEOUT, VR_EVR_TIMEOUT, VR_EVR_HTTP
} vr_evr_event_kind;

typedef enum {
    VR_EVR_NO_BODY, VR_EVR_MALFORMED, VR_EVR_MISSING, VR_EVR_INVALID,
    VR_EVR_DYADIC, VR_EVR_ZERO, VR_EVR_FIRST_ROW, VR_EVR_SECOND_ONLY,
    VR_EVR_UNQUALIFIED_MAX
} vr_evr_body_kind;

typedef struct {
    vr_evr_event_kind kind;
    uint64_t status;
    vr_evr_body_kind body;
    uint64_t count;
} vr_evr_event;

typedef struct {
    size_t consumed, delay_count;
    unsigned delays[2];
    bool succeeded;
    char error[256];
    vr_embedding_vector vector;
} vr_evr_result;

/* True describes a terminal virtual receipt; false means unsupported or
 * missing fixture data. No claim of actual connectivity or scheduling. */
bool vr_embedding_virtual_receipts(size_t expected, const vr_evr_event *events,
                                  size_t count, vr_evr_result *out);

#endif
