#ifndef VIDEOROLL_TERMINAL_CLEANUP_PLAN_H
#define VIDEOROLL_TERMINAL_CLEANUP_PLAN_H
#include "videoroll/db.h"
#include <stdatomic.h>

#define VR_CLEANUP_KEYS 1000U
typedef enum {VR_CLEANUP_HOLD,VR_CLEANUP_LEGACY_SNAPSHOT,VR_CLEANUP_NATIVE_SNAPSHOT} vr_cleanup_key_kind;
typedef struct {char *key;bool explicit_row;vr_cleanup_key_kind kind;} vr_cleanup_key;
typedef struct {
    bool parent_selected,parent_terminal,parent_busy,native_batch_safe,reference_fence_observed;
    size_t assets,subtitles,count;
    vr_cleanup_key keys[VR_CLEANUP_KEYS];
} vr_cleanup_task_plan;

bool vr_terminal_cleanup_resource_key(const char *key,const char *task,bool *known);
/* Rust's current publication-batch retention rule, under the caller transaction. */
bool vr_terminal_cleanup_batch_safe(vr_db_transaction *,const char *,
    const atomic_bool *,bool *safe,vr_error *);

/* Zero-initialize output and clear it before reuse. A snapshot never
 * authorizes filesystem removal by itself. The locked
 * variant retains the caller transaction and its row/table locks. */
bool vr_terminal_cleanup_plan_locked(vr_db_transaction *,const char *,
    const char *const orphan_keys[],size_t,const atomic_bool *,vr_cleanup_task_plan *,vr_error *);
bool vr_terminal_cleanup_legacy_locked(vr_db_transaction *,const char *,
    const char *const orphan_keys[],size_t,const atomic_bool *,vr_cleanup_task_plan *,vr_error *);
bool vr_terminal_cleanup_plan_read(vr_db_pool *,const char *,
    const char *const orphan_keys[],size_t,const atomic_bool *,vr_cleanup_task_plan *,vr_error *);
void vr_terminal_cleanup_plan_clear(vr_cleanup_task_plan *);
#endif
