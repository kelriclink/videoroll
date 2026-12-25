#ifndef VIDEOROLL_MODEL_SNAPSHOT_OPERATOR_H
#define VIDEOROLL_MODEL_SNAPSHOT_OPERATOR_H
#include "videoroll/model_fs_owner.h"
#include "videoroll/model_snapshot_staging.h"
/* Trusted private worker admission, no user-derived authority. Config
 * generation, root proof and HF credential selection must come from same
 * independently qualified operator; no DB/env-token loading implemented.
 * direct_transport_qualified means no configured proxy; proxy held. */
typedef struct {
    const char *approved_root;
    bool embedding_root,authenticated,canonical_raw,operator_qualified,
        config_generation_qualified,direct_transport_qualified,credential_bound;
    vr_model_fs_root_proof root;
    const char *token;size_t token_len;
} vr_snapshot_operator_input;
/* Actual B131/B144/B147 binding, no arbitrary URI or path authority.
 * Caller zero-initializes result, never reuses retained/uncertain result.
 * Return retained transaction on unknown; credential copy wiped and plan
 * detached after run even on retained uncertainty. No public recovery/
 * retry; caller must poison and retain exclusive operator domain. */
bool vr_snapshot_operator_execute(const vr_whisper_snapshot_plan *,const vr_snapshot_operator_input *,
    int64_t monotonic_deadline,const atomic_bool *,vr_snapshot_staging_result *);
#endif
