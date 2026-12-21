#ifndef VIDEOROLL_RENDER_RECOVERY_H
#define VIDEOROLL_RENDER_RECOVERY_H

#include "videoroll/db.h"

bool vr_render_recovery_tick(vr_db_pool *database, const char *storage_root,
                             size_t *settled, vr_error *error);

#endif
