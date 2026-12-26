#ifndef VR_V2_WORKFLOW_PAUSE_DRAFT_H
#define VR_V2_WORKFLOW_PAUSE_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_pause_owner vr_v2_pause_owner;
typedef enum {
    VR_V2_PAUSE_NO_ACK=0,VR_V2_PAUSE_WRITE_UNKNOWN,VR_V2_PAUSE_COMMITTED_HELD,
    VR_V2_PAUSE_COMMITTED
} vr_v2_pause_outcome;
/* No owner minting, HTTP, or ordinary call site. Exact one-shot V2 workflow pause. */
int vr_v2_workflow_pause_draft(vr_db_pool *,const vr_v2_pause_owner *,const char *,
    const atomic_bool *,vr_v2_pause_outcome *,char **,size_t *,vr_error *);
#endif
