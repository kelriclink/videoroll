#ifndef VIDEOROLL_OUTBOX_DISPATCH_NATIVE_H
#define VIDEOROLL_OUTBOX_DISPATCH_NATIVE_H

#include <signal.h>
#include "videoroll/db.h"

/* In native-only mode, look for one due notification from the C allowlist.
 * A sweep can span ticks; call repeatedly on the same dispatch thread and
 * pool to resume an unfinished sweep. This cursor is not a lease or receipt.
 * worked means one delivery was acknowledged, including a duplicate or
 * superseded event; deferring a notification does not set it. The call may
 * acknowledge a later notification after an earlier one failed; in that
 * case it returns false with the first error and worked is still true.
 * This is not an outbox drain or a publication receipt. */
bool vr_outbox_dispatch_native_tick(vr_db_pool *db, bool *worked, vr_error *error);

/* As above, but stop between page reads and consumer transactions when
 * stopping is set. A transaction already in progress is not interrupted. */
bool vr_outbox_dispatch_native_tick_until_stopped(vr_db_pool *db, const volatile sig_atomic_t *stopping,
                                                 bool *worked, vr_error *error);

#endif
