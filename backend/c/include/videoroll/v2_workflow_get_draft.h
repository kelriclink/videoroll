#ifndef VIDEOROLL_V2_WORKFLOW_GET_DRAFT_H
#define VIDEOROLL_V2_WORKFLOW_GET_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_workflow_get_owner vr_v2_workflow_get_owner;
typedef enum {VR_V2_WORKFLOW_GET_HELD=0,VR_V2_WORKFLOW_GET_READ,VR_V2_WORKFLOW_GET_NOT_FOUND}
    vr_v2_workflow_get_state;
typedef struct {
    vr_v2_workflow_get_state state;
    unsigned status;
    char *body;
    size_t length;
} vr_v2_workflow_get_result;
/* Four protected GET contracts, no route registration, private one-shot
 * owner has no issuer. True means complete response or exact detail 404.
 * Caller owns body; held leaves no partial response. */
bool vr_v2_workflow_get(vr_v2_workflow_get_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_workflow_get_result *,vr_error *);
#endif
