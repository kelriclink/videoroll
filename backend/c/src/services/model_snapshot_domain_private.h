#ifndef VR_MODEL_SNAPSHOT_DOMAIN_PRIVATE_H
#define VR_MODEL_SNAPSHOT_DOMAIN_PRIVATE_H
#include "videoroll/model_snapshot_operator.h"
#include "videoroll/model_fs_domain.h"
#include "model_snapshot_settings_private.h"
/* Private same-process standalone controller. No HTTP ingress, credential
 * owner or caller-supplied transport/callback authority. Plan must be an
 * anonymous Whisper snapshot at one immutable official HF commit.
 * A 503 with promoted=true and no ownership_uncertain/retained_tx is
 * known promotion plus terminal ACK, but final configuration held. Never
 * restore or retry it. The supervisor domain is poisoned for further use. */
bool vr_snapshot_operator_execute_whisper_domain(vr_model_fs_domain *,
    const vr_whisper_snapshot_plan *,vr_snapshot_settings_owner *,
    int64_t,const atomic_bool *,vr_snapshot_staging_result *);
/* Only the fixed concrete operator constructs this opaque one-shot
 * invocation, bound to the exact domain, acquired EX owner and callbacks.
 * Generic public staging stays hard false. */
typedef struct vr_snapshot_domain_run vr_snapshot_domain_run;
bool vr_snapshot_domain_run_verify(vr_snapshot_domain_run *,
    const vr_whisper_snapshot_plan *,const vr_snapshot_staging_ops *,int64_t,const atomic_bool *);
bool vr_whisper_snapshot_stage_execute_domain(vr_snapshot_domain_run *,
    const vr_whisper_snapshot_plan *,const vr_snapshot_staging_ops *,int64_t,
    const atomic_bool *,vr_snapshot_staging_result *);
#endif
