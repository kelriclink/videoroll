#ifndef VIDEOROLL_CLEANUP_STAGE_H
#define VIDEOROLL_CLEANUP_STAGE_H
#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct {
    char task[37],workflow[37],job[37],lease[37];
    int32_t generation;
} vr_cleanup_claim;
typedef enum {
    VR_CLEANUP_HELD=0,
    VR_CLEANUP_SKIPPED,
    VR_CLEANUP_SCHEDULED,
    VR_CLEANUP_COMMIT_UNKNOWN
} vr_cleanup_outcome;
/* Source-only exact already-claimed WorkItem. No claim, polling, filesystem,
 * unlink or GC. Native authority is hard false before argument/DB access.
 * Output must start HELD; unknown commit is preserved, not replay authority. */
bool vr_cleanup_stage_run(vr_db_pool *db,const vr_cleanup_claim *claim,
    const atomic_bool *cancelled,vr_cleanup_outcome *outcome,vr_error *error);
#endif
