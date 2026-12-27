#ifndef VIDEOROLL_TERMINAL_PENDING_H
#define VIDEOROLL_TERMINAL_PENDING_H
#include "videoroll/db.h"
#include <stdatomic.h>
#define VR_TERMINAL_PENDING_LIMIT 200U
typedef enum {
    VR_PENDING_INVALID_IDENTITY,
    VR_PENDING_TASK_MISSING,
    VR_PENDING_NOT_TERMINAL,
    VR_PENDING_BUSY,
    VR_PENDING_REFERENCED,
    VR_PENDING_UNREFERENCED_SNAPSHOT
} vr_pending_class;
typedef struct {
    size_t count;
    vr_pending_class rows[VR_TERMINAL_PENDING_LIMIT];
} vr_terminal_pending_report;
/* Pure original pending_identity predicate, bucket NULL is invalid;
 * absent/null JSON bucket is represented by empty string. */
bool vr_terminal_pending_identity(const char *setting,size_t setting_len,
                                  const char *key,size_t key_len,
                                  const char *bucket,size_t bucket_len,
                                  const char *requested,size_t requested_len,
                                  int64_t now_seconds,uint32_t now_nanoseconds,char task[37]);
/* Read-only DB snapshot, not an unlink permission. No filesystem calls,
 * mutations, locks on task rows, rotation or route activation. */
bool vr_terminal_pending_inspect(vr_db_pool *database,int64_t limit,
                                 const atomic_bool *cancelled,
                                 vr_terminal_pending_report *report,vr_error *error);
/* Shared original unsafe_to_delete DB predicate; caller holds only a
 * snapshot or appropriate original transaction, never authorization. */
bool vr_terminal_task_busy_snapshot(vr_db_transaction *tx,const char *task,bool *busy,vr_error *error);
/* Enqueue the original filesystem pending-delete receipt inside the
 * caller's existing transaction after a failed unlink. */
bool vr_terminal_pending_record(vr_db_transaction *,const char *key,vr_error *);
#endif
