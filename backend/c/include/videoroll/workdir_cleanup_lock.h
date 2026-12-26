#ifndef VIDEOROLL_WORKDIR_CLEANUP_LOCK_H
#define VIDEOROLL_WORKDIR_CLEANUP_LOCK_H
#include "videoroll/db.h"
#include <stdint.h>

/* Dormant cleanup lease only. Never scans or deletes paths. Owner is
 * internal and opaque, generated only after explicit opt-in acquisition. */
typedef struct {
    char owner[96];
    int64_t ttl_seconds;
    bool held;
} vr_workdir_cleanup_lease;
/* Shared exact Chrono RFC3339 parser (also used by terminal pending ledger). */
bool vr_workdir_cleanup_parse_instant(const char *until,size_t length,int64_t *seconds,uint32_t *nanoseconds);
/* Original chrono RFC3339 expiry predicate, length aware. */
bool vr_workdir_cleanup_lock_active(const char *until,size_t length,int64_t now_seconds,uint32_t now_nanoseconds);
/* 200 acquired; 409 disabled/live owner; 500 DB/time/resource failure.
 * Uses original shared app_settings lock row and does not bump version. */
int vr_workdir_cleanup_acquire(vr_db_pool *db,vr_workdir_cleanup_lease *lease,const char **detail,vr_error *error);
/* Safety extension: renew only the exact still-unexpired owner. A failed
 * renewal fences this lease (held=false), never reacquires it. Release the
 * retained owner conditionally even after a failed renewal. */
bool vr_workdir_cleanup_renew(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *error);
bool vr_workdir_cleanup_release(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *error);
/* No-op controller requires an exact observed owner release before a receipt. */
bool vr_workdir_cleanup_release_checked(vr_db_pool *db,vr_workdir_cleanup_lease *lease,vr_error *error);
#endif
