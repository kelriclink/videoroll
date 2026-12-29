#ifndef VIDEOROLL_RENDER_RECOVERY_H
#define VIDEOROLL_RENDER_RECOVERY_H

#include "videoroll/db.h"

/* A stop leaves completed units intact and does not start another unit. */
typedef bool (*vr_render_recovery_stop)(void);
bool vr_render_recovery_tick_interruptible(vr_db_pool *database, const char *storage_root,
                                           size_t *settled, vr_render_recovery_stop stopping,
                                           vr_error *error);

bool vr_render_recovery_tick(vr_db_pool *database, const char *storage_root,
                             size_t *settled, vr_error *error);

#endif
