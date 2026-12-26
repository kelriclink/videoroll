#ifndef VIDEOROLL_DB_RECOMMEND_READ_H
#define VIDEOROLL_DB_RECOMMEND_READ_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Private fixed-query owner for H1 recommendation, not a generic SQL
 * executor. Caller owns a dedicated pre-opened single pool, same-thread
 * session and cancel/stopping pointers through finish/abort. */
typedef struct vr_db_recommend_read vr_db_recommend_read;
typedef enum {
    VR_DB_RECOMMEND_COOKIE,VR_DB_RECOMMEND_SNAPSHOT
} vr_db_recommend_read_kind;
typedef enum {
    VR_DB_RECOMMEND_READ_COOKIE,VR_DB_RECOMMEND_READ_BOUNDS,
    VR_DB_RECOMMEND_READ_PROFILE,VR_DB_RECOMMEND_READ_SELECTION,
    VR_DB_RECOMMEND_READ_CREDENTIAL,VR_DB_RECOMMEND_READ_SUMMARY
} vr_db_recommend_read_id;
/* Deadline is absolute CLOCK_MONOTONIC milliseconds, not per-query.
 * Initial *out must be NULL. No pool creation/reconnect. */
bool vr_db_recommend_read_begin(vr_db_pool *,vr_db_recommend_read_kind,
    int64_t deadline_ms,const atomic_bool *cancel,const atomic_bool *stopping,
    vr_db_recommend_read **out,vr_error *);
/* Fixed ordered queries: cookie (0 params) OR bounds (canonical task key
 * or SQL NULL), profile (0), selection (four trusted selected strings),
 * credential (same four, only after successful preflight), optional
 * summary (same task key). Initial *result must be NULL. */
bool vr_db_recommend_read_query(vr_db_recommend_read *,vr_db_recommend_read_id,
    int parameter_count,const char *const values[],vr_db_result **result,vr_error *);
/* Both paths close read-only transaction by bounded ROLLBACK when live;
 * failed/unknown/pending session discards its exact connection. No COMMIT.
 * Finish/abort consume *owned; abort never retries a pending command. */
bool vr_db_recommend_read_finish(vr_db_recommend_read **owned,vr_error *);
void vr_db_recommend_read_abort(vr_db_recommend_read **owned);
#endif
