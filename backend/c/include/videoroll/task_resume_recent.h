#ifndef VIDEOROLL_TASK_RESUME_RECENT_H
#define VIDEOROLL_TASK_RESUME_RECENT_H

#include "videoroll/db.h"

#include <stdint.h>

int vr_task_resume_failed_recent_json(vr_db_pool *database,
                                      const char *storage_root,
                                      int64_t window_hours,
                                      int64_t limit,
                                      char **json,
                                      vr_error *error);

#endif
