#ifndef VIDEOROLL_PUBLISH_BATCH_SETTLE_H
#define VIDEOROLL_PUBLISH_BATCH_SETTLE_H

#include "videoroll/db.h"

/* Reconcile one current native mixed batch from durable terminal receipts.
 * True means the transaction committed; changed is false for ineligible,
 * unresolved or already settled batches. Never executes queued events. */
bool vr_publish_batch_settle(vr_db_pool *pool, const char *task_id,
                             const char *batch_id, bool *changed, vr_error *error);

#endif
