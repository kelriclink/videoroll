#ifndef VIDEOROLL_PUBLISH_CANCEL_RECONCILE_H
#define VIDEOROLL_PUBLISH_CANCEL_RECONCILE_H
#include "videoroll/db.h"
/* Transaction-scoped uncertainty recording; no dispatch or transfer. */
bool vr_publish_cancel_mark_uncertain(vr_db_transaction *tx,const char *flow,vr_error *error);
/* Original native SAU post-update batch aggregate, called only inside
 * B106 owned synthetic transaction with the Task and three exact receipt
 * ledgers already locked/updated. Default hard-off, never dispatches. */
bool vr_publish_native_sau_batch_reconcile_draft(vr_db_transaction *tx,
    const char *task,const char *batch,const char *job,const char *event,
    const char *generation,const char *marker,vr_error *error);
/* B128 post-start observed result continuation. Exact durable started
 * timestamp and current generation plus same-transaction terminal triple,
 * only original submitted-unverified or post-start unknown receipts.
 * No transport result/approval accepted directly and no dispatch.
 * Default-off requires both batch and observed Worker compile gates. */
bool vr_publish_native_sau_observed_batch_reconcile_draft(vr_db_transaction *tx,
    const char *task,const char *batch,const char *job,const char *event,
    const char *generation,const char *started_at,const char *marker,vr_error *error);
#endif
