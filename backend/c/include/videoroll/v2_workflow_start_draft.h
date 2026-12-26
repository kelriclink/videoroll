#ifndef VIDEOROLL_V2_WORKFLOW_START_DRAFT_H
#define VIDEOROLL_V2_WORKFLOW_START_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_workflow_start_owner vr_v2_workflow_start_owner;
typedef enum {
    VR_V2_START_HELD=0, VR_V2_START_REJECTED, VR_V2_START_UNKNOWN,
    VR_V2_START_ACK_HELD, VR_V2_START_READ
} vr_v2_workflow_start_state;
typedef struct {
    vr_v2_workflow_start_state state;
    unsigned status;
    char workflow_id[37]; /* acknowledged identity only */
    char *body;
    size_t length;
} vr_v2_workflow_start_result;
/* No constructor, no route. Empty result required. ACK_HELD and UNKNOWN
 * must never be retried. True means rejection or complete read response. */
bool vr_v2_workflow_start(vr_v2_workflow_start_owner *owner,vr_db_pool *db,
    const atomic_bool *cancelled,vr_v2_workflow_start_result *result,vr_error *error);
#endif
