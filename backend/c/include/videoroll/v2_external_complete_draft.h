#ifndef VIDEOROLL_V2_EXTERNAL_COMPLETE_DRAFT_H
#define VIDEOROLL_V2_EXTERNAL_COMPLETE_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct vr_v2_external_complete_owner vr_v2_external_complete_owner;
typedef enum {
    VR_V2_EXT_COMPLETE_HELD=0, VR_V2_EXT_COMPLETE_PREWRITE,
    VR_V2_EXT_COMPLETE_REPLAY_ACK_UNKNOWN, VR_V2_EXT_COMPLETE_WRITE_ROLLBACK_UNCONFIRMED,
    VR_V2_EXT_COMPLETE_COMMIT_UNKNOWN, VR_V2_EXT_COMPLETE_ACK_RETAINED,
    VR_V2_EXT_COMPLETE_REPLAY, VR_V2_EXT_COMPLETE_COMMITTED
} vr_v2_external_complete_outcome;

/* Decoded native /jobs/{id}/complete receipt. Unminted one-use owner.
 * All-stage exact replay; fresh Cleanup, manual-only Download or qualified SourceRecovery settlement. No storage or
 * provider work. Result Value is raw JSON with explicit length. Outputs
 * must be empty; commit uncertainty distinct from acknowledged retention. */
unsigned int vr_v2_external_complete_draft(vr_db_pool *,vr_v2_external_complete_owner *,
    const char *job_id,const char *ticket,size_t ticket_len,const char *result,size_t result_len,
    const atomic_bool *cancel,vr_v2_external_complete_outcome *,char **response,size_t *response_len,vr_error *);
#endif
