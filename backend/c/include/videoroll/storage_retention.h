#ifndef VIDEOROLL_STORAGE_RETENTION_H
#define VIDEOROLL_STORAGE_RETENTION_H

#include "videoroll/db.h"
#include <signal.h>

typedef struct {
    size_t terminal, published, deferred;
} vr_retention_stats;

/* Reconcile DB ownership only. Never resolve paths or collect files. */
bool vr_storage_retention_tick(vr_db_pool *db, uint64_t failed_seconds,
                               const volatile sig_atomic_t *stop, vr_retention_stats *stats,
                               vr_error *error);

#endif
