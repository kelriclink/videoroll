#ifndef VIDEOROLL_WORKDIR_MAINTENANCE_H
#define VIDEOROLL_WORKDIR_MAINTENANCE_H
#include "videoroll/db.h"
#include "videoroll/workdir_cleanup_lock.h"
#include <stdatomic.h>
/* Read-only legacy workdir report; caller frees response. */
bool vr_workdir_maintenance_json(vr_db_pool *database, const atomic_bool *cancelled,
                                 char **response, vr_error *error);
/* Dormant snapshot proof only; never authorizes unlink. Capture retains
 * immutable root/parent/candidate descriptor identity and scan fingerprint.
 * Fresh proof rechecks both disk and DB under a still-owned lease. */
typedef struct vr_workdir_candidate vr_workdir_candidate;
bool vr_workdir_candidate_capture(const char *root, const char *relative,
                                  const atomic_bool *cancelled,
                                  vr_workdir_candidate **out, vr_error *error);
bool vr_workdir_candidate_recheck(vr_db_pool *database, vr_workdir_cleanup_lease *lease,
                                  const vr_workdir_candidate *candidate,
                                  const atomic_bool *cancelled, vr_error *error);
void vr_workdir_candidate_free(vr_workdir_candidate *candidate);
#endif
