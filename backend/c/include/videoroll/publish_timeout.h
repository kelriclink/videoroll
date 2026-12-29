#ifndef VIDEOROLL_PUBLISH_TIMEOUT_H
#define VIDEOROLL_PUBLISH_TIMEOUT_H

#include "videoroll/db.h"
#include <signal.h>

/* Zero-initialize before the first tick. The maintenance loop owns this cursor. */
typedef struct {
    char updated_at[64];
    char task_id[37];
} vr_publish_timeout_cursor;

typedef struct {
    size_t scanned, recovered, deferred, errors;
    bool gate_busy;
} vr_publish_timeout_stats;

int64_t vr_publish_timeout_hours(void);

/* Original publication evidence fence, under the caller's task transaction. */
bool vr_publish_timeout_publication_fence(vr_db_transaction *tx, const char *task_id,
                                          bool *blocked, vr_error *error);

/* Scan at most 100 old tasks. database_url must identify the same database as
 * pool; the advisory lock is held on a fresh independent session. No external
 * uploads, retry starts or dispatches occur. The caller owns scheduling.
 * An optional stop flag prevents starting the next task transaction; the last
 * completed task cursor is kept. A per-task error defers that task; a
 * scan/session error returns false. */
bool vr_publish_timeout_tick(vr_db_pool *pool, const char *database_url, int64_t hours,
                             vr_publish_timeout_cursor *cursor,
                             vr_publish_timeout_stats *stats,
                             const volatile sig_atomic_t *stop, vr_error *error);

#endif
