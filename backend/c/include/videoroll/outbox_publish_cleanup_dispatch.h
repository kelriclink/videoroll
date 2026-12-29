#ifndef VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_DISPATCH_H
#define VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_DISPATCH_H

#include "videoroll/db.h"
#include <signal.h>

/* Zero-initialize. This read position is process-local, not a claim or receipt. */
typedef struct {
    char cutoff[64];
    char available_at[64];
    char created_at[64];
    char event_id[37];
} vr_publish_cleanup_cursor;

bool vr_outbox_publish_cleanup_enabled(void);
bool vr_outbox_publish_cleanup_tick(vr_db_pool *db, vr_publish_cleanup_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error);

#endif
