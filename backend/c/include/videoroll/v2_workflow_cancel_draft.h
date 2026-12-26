#ifndef VIDEOROLL_V2_WORKFLOW_CANCEL_DRAFT_H
#define VIDEOROLL_V2_WORKFLOW_CANCEL_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct vr_v2_workflow_cancel_owner vr_v2_workflow_cancel_owner;
typedef enum {
    VR_V2_CANCEL_HELD=0,VR_V2_CANCEL_NO_WRITE,
    VR_V2_CANCEL_WRITE_ROLLBACK_UNCONFIRMED,VR_V2_CANCEL_COMMIT_UNKNOWN,
    VR_V2_CANCEL_COMMITTED_READBACK_HELD,VR_V2_CANCEL_COMMITTED
} vr_v2_workflow_cancel_outcome;
/* Dormant workflow-ID native owner. Acknowledged commit survives readback
 * hold/cancellation. No registration, route or retry authority. */
unsigned vr_v2_workflow_cancel_draft(vr_db_pool *,vr_v2_workflow_cancel_owner *,
    const char *,const atomic_bool *,vr_v2_workflow_cancel_outcome *,char **,size_t *,vr_error *);
#endif
