#ifndef VIDEOROLL_RENDER_DISPATCH_H
#define VIDEOROLL_RENDER_DISPATCH_H

#include "videoroll/config.h"
#include "videoroll/db.h"

/* Claim and hand off one render stage. The optional IDs scope the claim. */
bool vr_render_dispatch_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *dispatched,vr_error *error);
bool vr_render_local_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *rendered,vr_error *error);

#endif
