#ifndef VIDEOROLL_STAGE_GATEWAY_DRAFT_H
#define VIDEOROLL_STAGE_GATEWAY_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_stage_gateway_owner vr_stage_gateway_owner;
typedef enum {VR_GATEWAY_SUBTITLE,VR_GATEWAY_DUBBING,VR_GATEWAY_PUBLISH} vr_gateway_stage;
typedef struct {
    char task[37],workflow[37],job[37],lease[37];
    int32_t generation;
    vr_gateway_stage stage;
} vr_gateway_item;
typedef enum {
    VR_GATEWAY_HELD=0,VR_GATEWAY_DISPATCH_UNKNOWN,VR_GATEWAY_AWAITING,
    VR_GATEWAY_COMPLETED_HELD,VR_GATEWAY_SKIPPED_HELD,VR_GATEWAY_COMMIT_UNKNOWN
} vr_gateway_state;
typedef struct {
    bool attempted;
    vr_gateway_state state;
    long http_status;
    char *private_response;
    size_t response_length;
} vr_gateway_receipt;
/* Unminted private owner. No public constructor or production caller.
 * Empty receipt required. Attempted/unknown survives all failures. Completed
 * and skipped bodies belong to a future stage-specific settlement owner. */
bool vr_gateway_stage_run(vr_stage_gateway_owner *owner,vr_db_pool *db,
    const vr_gateway_item *item,const atomic_bool *cancelled,
    vr_gateway_receipt *receipt,vr_error *error);
/* Explicit disposal only after recording attempt/uncertainty. */
void vr_gateway_receipt_clear(vr_gateway_receipt *receipt);
#endif
