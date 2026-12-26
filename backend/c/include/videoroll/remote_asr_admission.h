#ifndef VIDEOROLL_REMOTE_ASR_ADMISSION_H
#define VIDEOROLL_REMOTE_ASR_ADMISSION_H
#include "videoroll/native_subtitle_lease.h"
#include <stdatomic.h>
/* Source-only dedicated provider session. No registered owner/observation
 * constructors, provider endpoint, secret, media, or transport in this API. */
typedef enum {VR_REMOTE_ASR_EXTERNAL,VR_REMOTE_ASR_GROQ,VR_REMOTE_ASR_CLOUDFLARE} vr_remote_asr_kind;
typedef struct vr_remote_asr_owner vr_remote_asr_owner;
typedef struct vr_remote_asr_admission vr_remote_asr_admission;
typedef struct vr_remote_asr_observation vr_remote_asr_observation;
typedef enum {
    VR_REMOTE_ASR_HELD,VR_REMOTE_ASR_READY,VR_REMOTE_ASR_ATTEMPT,VR_REMOTE_ASR_RETRY,
    VR_REMOTE_ASR_RESPONSE,VR_REMOTE_ASR_FAILED,VR_REMOTE_ASR_STALE,
    VR_REMOTE_ASR_UNCERTAIN,
    VR_REMOTE_ASR_CACHED_WINDOW /* separately restored checkpoint, no provider observation */
} vr_remote_asr_disposition;
typedef struct {
    uint64_t sequence,timeout_ms;
    bool extended_external_fields;
} vr_remote_asr_attempt;
/* RESPONSE means only an observed completed provider transport; caller
 * still owns typed ASR response normalization, lease and job settlement.
 * Owner registration is consumed exactly once; never reset after failure.
 * Each new legitimate chunk requires its own independently minted grant. */
vr_remote_asr_disposition vr_remote_asr_admission_create(vr_remote_asr_owner *,vr_remote_asr_kind,
    int64_t absolute_deadline,const atomic_bool *cancel,vr_remote_asr_admission **,vr_error *);
vr_remote_asr_disposition vr_remote_asr_attempt_begin(vr_remote_asr_admission *,const atomic_bool *,
    vr_remote_asr_attempt *,vr_error *);
vr_remote_asr_disposition vr_remote_asr_attempt_heartbeat(vr_remote_asr_admission *,uint64_t sequence,
    const atomic_bool *,vr_error *);
vr_remote_asr_disposition vr_remote_asr_attempt_finish(vr_remote_asr_admission *,
    const vr_remote_asr_observation *,const atomic_bool *,vr_error *);
/* Only known-quiesced owner may release; unknown remains retained, never
 * reset/reconnect/release or overwrite. No provider cancellation implied. */
bool vr_remote_asr_admission_close(vr_remote_asr_admission **,vr_error *);
#endif
