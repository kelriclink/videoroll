#ifndef VIDEOROLL_TASK_PUBLISH_RECONCILE_H
#define VIDEOROLL_TASK_PUBLISH_RECONCILE_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

#define VR_TASK_PUBLISH_RECONCILE_LIMIT 500U

/*
 * Apply the original read-time standalone-publication compensation to only
 * the task IDs selected by a public list/detail read. A table-lock conflict
 * is intentionally a successful no-op; a later read can retry it.
 */
bool vr_task_publish_reconcile(vr_db_pool *database,
                               const char *const task_ids[], size_t task_count,
                               bool repaired[], size_t repaired_capacity,
                               vr_error *error);

#endif
