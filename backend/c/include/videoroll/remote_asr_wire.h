#ifndef VIDEOROLL_REMOTE_ASR_WIRE_H
#define VIDEOROLL_REMOTE_ASR_WIRE_H
#include "videoroll/remote_asr_admission.h"
#include <yyjson.h>
/* Opaque registered single chunk wire owner, no constructor/credential or
 * media filename in public API. No active caller. RESPONSE is a validated
 * provider Value, never normalized ASR segments or job completion. */
typedef struct vr_remote_asr_wire_owner vr_remote_asr_wire_owner;
typedef struct vr_remote_asr_wire_retained vr_remote_asr_wire_retained;
typedef struct vr_remote_asr_normalized vr_remote_asr_normalized;
typedef struct {
    vr_remote_asr_disposition disposition;
    yyjson_doc *provider_value;
    /* Opaque B218 typed response; separate from transport RESPONSE.
     * No caller/accessor or job completion exists. */
    vr_remote_asr_normalized *normalized;
    /* Separate pre-provider cache result/evidence. Never a transport
     * RESPONSE, usage attempt or newly normalized provider Value. */
    vr_remote_asr_normalized *cached_window;
    vr_remote_asr_wire_retained *retained;
    bool ownership_uncertain;
} vr_remote_asr_wire_result;
void vr_remote_asr_wire_run(vr_remote_asr_admission *,vr_remote_asr_wire_owner *,const atomic_bool *,
    vr_remote_asr_wire_result *,vr_error *);
/* Clear only a known-quiesced result. Admission is separately retained by
 * its caller; uncertain wire resources and owner must not be retried/freed. */
void vr_remote_asr_wire_result_clear(vr_remote_asr_wire_result *);
#endif
