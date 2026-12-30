#ifndef VIDEOROLL_RENDER_SUBTITLES_H
#define VIDEOROLL_RENDER_SUBTITLES_H

#include "videoroll/config.h"
#include "videoroll/db.h"

/* Read-only preparation for a current native render. The caller owns the
 * returned bytes. Publishing a file still requires a render lease. */
bool vr_render_snapshot_ass(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool overlay_band,char **script,size_t *bytes,vr_error *error);
#endif
