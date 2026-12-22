#ifndef VIDEOROLL_TASK_ASSET_DELETE_H
#define VIDEOROLL_TASK_ASSET_DELETE_H

#include "videoroll/db.h"

int vr_task_asset_delete(vr_db_pool *database, const char *task_id,
                         const char *asset_id, vr_error *error);

#endif
