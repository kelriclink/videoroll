#ifndef VIDEOROLL_V2_TASK_INFO_DRAFT_H
#define VIDEOROLL_V2_TASK_INFO_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_task_info_owner vr_v2_task_info_owner;
typedef struct {
    unsigned status; /* 0 held, 200 data, 400 typed query rejection, 404 absent task */
    char *body;       /* caller owns JSON only on 200 */
    size_t length;
} vr_v2_task_info_result;
/* Native V2 TaskInfo GET list/detail, not V1 task management.
 * Opaque request-specific owner (no mint), no route, empty result required. */
bool vr_v2_task_info_read(vr_v2_task_info_owner *owner, vr_db_pool *db,
    const atomic_bool *cancelled, vr_v2_task_info_result *result, vr_error *error);
#endif
