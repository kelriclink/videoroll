#ifndef VIDEOROLL_OUTBOX_BATCH_ADOPT_H
#define VIDEOROLL_OUTBOX_BATCH_ADOPT_H

#include "videoroll/db.h"

/* Offline cutover only. Caller must stop all producers and consumers first.
 * Adopts untouched batch notifications and cleanup envelopes, never executes
 * them. The count is valid only after a successful commit; it does not certify
 * readiness of any other queue or resolution of historical deliveries. */
bool vr_outbox_batch_adopt(vr_db_pool *pool, bool quiesced,
                           unsigned long *adopted, vr_error *error);

#endif
