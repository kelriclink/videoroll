#ifndef VIDEOROLL_WORKDIR_MAINTENANCE_H
#define VIDEOROLL_WORKDIR_MAINTENANCE_H
#include "videoroll/db.h"
#include "videoroll/workdir_cleanup_lock.h"
#include <stdatomic.h>
/* Caller owns response; filesystem work runs off the HTTP event loop. */
int vr_workdir_cleanup(vr_db_pool *,const atomic_bool *,char **,const char **,vr_error *);
/* Read-only legacy workdir report; caller frees response. */
bool vr_workdir_maintenance_json(vr_db_pool *database, const atomic_bool *cancelled,
                                 char **response, vr_error *error);
/* Original cleanup positive subset: only an initial report with zero candidates.
 * Holds reclaimable workdirs without deletion. Returned body is caller-owned. */
int vr_workdir_cleanup_noop(vr_db_pool *,const atomic_bool *,char **,vr_error *);
/* Dormant snapshot proof only; never authorizes unlink. Begin retains
 * immutable root/parent/candidate descriptor identity and scan fingerprint.
 * Fresh proof rechecks both disk and DB under a still-owned lease. */
typedef struct vr_workdir_candidate vr_workdir_candidate;
/* Initial single-candidate report and exact opaque identity stamp from
 * the same held descriptor snapshot. Caller frees report and stamp.
 * Initially ineligible candidates return false; no path-only recheck API. */
bool vr_workdir_candidate_begin(vr_db_pool *database,vr_workdir_cleanup_lease *lease,
                                const char *root,const char *relative,const atomic_bool *cancelled,
                                vr_workdir_candidate **out,char **report,vr_error *error);
bool vr_workdir_candidate_recheck(vr_db_pool *database, vr_workdir_cleanup_lease *lease,
                                  const vr_workdir_candidate *candidate,
                                  const atomic_bool *cancelled, vr_error *error);
/* Same-transaction read-only reclassification and descriptor fingerprint
 * under an exact still-live cleanup lease; no separate pool renewal.
 * Caller owns full producer fence; does not authorize removal itself. */
struct vr_cleanup_fixture_fs;
bool vr_workdir_candidate_recheck_tx_draft(vr_db_pool *,struct vr_cleanup_fixture_fs *,vr_db_transaction *,vr_workdir_cleanup_lease *,
    const vr_workdir_candidate *,const atomic_bool *,vr_error *);
void vr_workdir_candidate_free(vr_workdir_candidate *candidate);
/* Dormant dry run only. Original before/after read report DTOs retain
 * zero deletion fields. Counts represent proofs, never deletion permission.
 * Caller clears result; failed calls return an empty result. */
typedef struct {
    char *before_json, *after_json;
    size_t considered, verified, retained, limited;
} vr_workdir_cleanup_dry_result;
bool vr_workdir_cleanup_dry_run(vr_db_pool *database,const atomic_bool *cancelled,
                                vr_workdir_cleanup_dry_result *result,vr_error *error);
void vr_workdir_cleanup_dry_clear(vr_workdir_cleanup_dry_result *result);
#endif
