#ifndef VIDEOROLL_TASK_CONTROL_H
#define VIDEOROLL_TASK_CONTROL_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

/* Apply the V1 per-task reversible stop or resume transaction. */
int vr_task_control(vr_db_pool *database, const char *task_id, bool stop,
                    vr_error *error);

/* Apply the V1 all-task stop/resume transaction, including its 1000-row cap. */
int vr_task_control_bulk(vr_db_pool *database, bool stop,
                         size_t *matched_count, size_t *changed_count,
                         vr_error *error);

/* Workflow-specific native dubbing pause/cancel. Risky sibling publish is deferred safely. */
int vr_dubbing_job_control(vr_db_pool *database,const char *task_id,
                            const char *job_id,const char *action,vr_error *error);

#endif
