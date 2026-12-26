#ifndef VIDEOROLL_WORKFLOW_START_PRIVATE_H
#define VIDEOROLL_WORKFLOW_START_PRIVATE_H
#include "videoroll/v2_workflow_start_draft.h"
/* Shared V1 transaction core owns the native opaque authority and commit
 * identity. These are private internal seams, not standalone API authority. */
bool vr_v2_workflow_start_admit(vr_v2_workflow_start_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_workflow_start_result *,vr_error *);
bool vr_v2_workflow_start_read_permitted(vr_v2_workflow_start_owner *,vr_db_pool *,
    const atomic_bool *,const char *);
bool vr_v2_workflow_start_read_fence(vr_v2_workflow_start_owner *,vr_db_pool *,
    const atomic_bool *,const char *,vr_db_transaction *,vr_error *);
#endif
