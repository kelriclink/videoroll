#ifndef VIDEOROLL_PUBLISH_CANCEL_RECONCILE_H
#define VIDEOROLL_PUBLISH_CANCEL_RECONCILE_H
#include "videoroll/db.h"
/* Transaction-scoped uncertainty recording; no dispatch or transfer. */
bool vr_publish_cancel_mark_uncertain(vr_db_transaction *tx,const char *flow,vr_error *error);
#endif
