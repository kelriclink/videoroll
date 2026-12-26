#ifndef VIDEOROLL_V2_WORKFLOW_RESUME_DRAFT_H
#define VIDEOROLL_V2_WORKFLOW_RESUME_DRAFT_H

#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct vr_v2_workflow_resume_owner vr_v2_workflow_resume_owner;
typedef enum {
    VR_V2_RESUME_HELD = 0,
    VR_V2_RESUME_NOT_COMMITTED,
    VR_V2_RESUME_WRITE_ROLLBACK_UNCONFIRMED,
    VR_V2_RESUME_COMMIT_UNKNOWN,
    VR_V2_RESUME_COMMITTED_READBACK_HELD,
    VR_V2_RESUME_COMMITTED
} vr_v2_workflow_resume_outcome;

/* Native V2 workflow-ID one-use core, not legacy per-task control.
 * Caller must supply HELD, NULL response, zero length, and the bound cancel
 * flag. Nonempty outputs are refused without clobber. No owner mint, route,
 * or auth integration. Write/rollback and commit uncertainty retain the
 * attempted IDs; acknowledged commits survive later cancellation/read holds. */
unsigned int vr_v2_workflow_resume_draft(
    vr_db_pool *db, vr_v2_workflow_resume_owner *owner,
    const char *workflow_id, const atomic_bool *cancel,
    vr_v2_workflow_resume_outcome *outcome, char **response,
    size_t *response_length, vr_error *error);

#endif
