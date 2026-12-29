#ifndef VIDEOROLL_OUTBOX_PUBLISH_DISPATCH_H
#define VIDEOROLL_OUTBOX_PUBLISH_DISPATCH_H

#include "videoroll/db.h"
#include <signal.h>

/* Zero-initialize, and use a separate cursor per event type. This is a
 * process-local read position, not a durable claim or receipt. */
typedef struct {
    char cutoff[64];
    char available_at[64];
    char created_at[64];
    char event_id[37];
} vr_publish_outbox_cursor;

bool vr_outbox_publish_native_only(void);
bool vr_outbox_batch_finished_tick(vr_db_pool *db, vr_publish_outbox_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error);

#endif
