#ifndef VIDEOROLL_DOWNLOAD_RECOVERY_H
#define VIDEOROLL_DOWNLOAD_RECOVERY_H
#include "videoroll/db.h"

/* Caller owns the transaction; a successful queued result must be committed.
 * False requires rollback (strict ledger/metadata proof may fail after
 * provisional writes); never report queued until owned commit succeeds. */
bool vr_download_recover_missing(vr_db_transaction *transaction,
                                 const char *storage_root, const char *task_id,
                                 bool *queued, vr_error *error);
#endif
