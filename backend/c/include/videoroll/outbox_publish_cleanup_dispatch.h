#ifndef VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_DISPATCH_H
#define VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_DISPATCH_H

#include "videoroll/outbox_publish_dispatch.h"

typedef vr_publish_outbox_cursor vr_publish_cleanup_cursor;

bool vr_outbox_publish_cleanup_enabled(void);
bool vr_outbox_publish_cleanup_tick(vr_db_pool *db, vr_publish_cleanup_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error);

#endif
