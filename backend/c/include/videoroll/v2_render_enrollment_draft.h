#ifndef VR_V2_RENDER_ENROLLMENT_DRAFT_H
#define VR_V2_RENDER_ENROLLMENT_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_render_enrollment_owner vr_v2_render_enrollment_owner;
typedef enum {
    VR_V2_ENROLLMENT_HELD=0,VR_V2_ENROLLMENT_REJECTED,
    VR_V2_ENROLLMENT_WRITE_UNKNOWN,VR_V2_ENROLLMENT_ACK_HELD,
    VR_V2_ENROLLMENT_CREATED
} vr_v2_enrollment_state;
typedef struct {
    vr_v2_enrollment_state state;
    unsigned status;
    char *body;
    size_t length;
} vr_v2_enrollment_result;
/* Dormant protected one-use native admin enrollment. No owner mint or
 * production route. Result contains the secret only after acknowledged
 * insert and qualified readback; use the secure result clear routine. */
bool vr_v2_render_enrollment_create_draft(vr_v2_render_enrollment_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_enrollment_result *,vr_error *);
void vr_v2_render_enrollment_result_clear(vr_v2_enrollment_result *);
#endif
