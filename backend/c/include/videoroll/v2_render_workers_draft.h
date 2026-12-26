#ifndef VIDEOROLL_V2_RENDER_WORKERS_DRAFT_H
#define VIDEOROLL_V2_RENDER_WORKERS_DRAFT_H

#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct vr_v2_render_workers_owner vr_v2_render_workers_owner;
typedef struct {
    unsigned status; /* 0 held, 200 complete list, 404 selected worker vanished */
    char *body;       /* caller owns complete JSON, NULL on error */
    size_t length;
} vr_v2_render_workers_result;

/* Native protected GET /api/v2/render/workers only. No owner mint, no route.
 * Caller must supply an empty result; a failed/held request exposes no prefix. */
bool vr_v2_render_workers_read(vr_v2_render_workers_owner *owner, vr_db_pool *db,
    const atomic_bool *cancelled, vr_v2_render_workers_result *result, vr_error *error);
#endif
