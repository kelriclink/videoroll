#ifndef VIDEOROLL_OUTBOX_AUDIT_H
#define VIDEOROLL_OUTBOX_AUDIT_H

#include "videoroll/db.h"

/* A delivery inventory only. On success, the caller owns *json (free()).
 * On failure, *json is NULL and there is no readiness verdict. */
bool vr_outbox_audit(vr_db_pool *db, char **json, bool *ready, vr_error *error);

/* Use a caller-owned read-only snapshot, e.g. for standalone preflight. */
bool vr_outbox_audit_snapshot(vr_db_transaction *tx, char **json, bool *ready, vr_error *error);

#endif
