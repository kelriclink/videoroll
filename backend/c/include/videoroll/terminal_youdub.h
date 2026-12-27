#ifndef VIDEOROLL_TERMINAL_YOUDUB_H
#define VIDEOROLL_TERMINAL_YOUDUB_H
#include "videoroll/db.h"
#include <stdatomic.h>

#define VR_YOUDUB_CANDIDATES 512U
typedef struct {char task[37],flow[37],job[37],native[37];} vr_terminal_youdub_candidate;
typedef struct {size_t count;vr_terminal_youdub_candidate rows[VR_YOUDUB_CANDIDATES];} vr_terminal_youdub_page;

/* Candidate enumeration and original UUIDv5 receipt identity. No filesystem
 * access or deletion. Page is bounded to Rust's first 512 ordered rows. */
bool vr_terminal_youdub_candidates(vr_db_pool *,const atomic_bool *,
    vr_terminal_youdub_page *,vr_error *);
bool vr_terminal_youdub_identity(const vr_terminal_youdub_candidate *);
/* Re-check the task, active work, native receipt, holds and publication policy.
 * On true, *locked is NULL for a skipped candidate, otherwise it is a caller-
 * owned transaction retaining the task-row lock. This proof alone does not
 * authorize direct filesystem operations. */
bool vr_terminal_youdub_lock(vr_db_pool *,const vr_terminal_youdub_candidate *,
    const atomic_bool *,vr_db_transaction **locked,vr_error *);
#endif
