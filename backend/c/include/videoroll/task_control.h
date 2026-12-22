#ifndef VIDEOROLL_TASK_CONTROL_H
#define VIDEOROLL_TASK_CONTROL_H

#include "videoroll/db.h"

#include <stdbool.h>

/* Apply the V1 per-task reversible stop or resume transaction. */
int vr_task_control(vr_db_pool *database, const char *task_id, bool stop,
                    vr_error *error);

#endif
