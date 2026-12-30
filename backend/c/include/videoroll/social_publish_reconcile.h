#ifndef VIDEOROLL_SOCIAL_PUBLISH_RECONCILE_H
#define VIDEOROLL_SOCIAL_PUBLISH_RECONCILE_H

#include "videoroll/db.h"
#include <signal.h>

/* DB-only. Pass the resident stop flag, or NULL for a one-shot tick. */
int vr_social_reconcile_tick(vr_db_pool *pool, const volatile sig_atomic_t *stopping);

#endif
