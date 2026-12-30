#ifndef VR_SAU_RECEIPT_RECONCILE_PRIVATE_H
#define VR_SAU_RECEIPT_RECONCILE_PRIVATE_H

#include "videoroll/db.h"

/* The authenticated receipt handler holds the task and batch locks and has
 * checked the original mixed ledger and updated the job in this transaction. */
bool vr_publish_sau_receipt_reconcile(vr_db_transaction *tx, const char *task,
                                      const char *batch, vr_error *error);

#endif
