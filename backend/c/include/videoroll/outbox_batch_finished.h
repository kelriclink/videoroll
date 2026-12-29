#ifndef VIDEOROLL_OUTBOX_BATCH_FINISHED_H
#define VIDEOROLL_OUTBOX_BATCH_FINISHED_H

#include "videoroll/db.h"

/* Consume one due rust.publish.batch_finished event, in native-only mode.
 * Returns true after COMMIT; acknowledged is true only for completed delivery
 * (new, duplicate or superseded), not for deferred or ineligible events.
 * On error acknowledged is false. No publication or workflow transition. */
bool vr_outbox_batch_finished(vr_db_pool *pool, const char *event_id,
                              bool *acknowledged, vr_error *error);

#endif
