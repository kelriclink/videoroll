#ifndef VIDEOROLL_TASK_PLAYOUT_H
#define VIDEOROLL_TASK_PLAYOUT_H

#include "videoroll/db.h"

int vr_task_asset_add_playout(vr_db_pool *database, const char *storage_root,
                              const char *playout_root, const char *task_id,
                              const char *asset_id, char **response,
                              vr_error *error);

#endif
