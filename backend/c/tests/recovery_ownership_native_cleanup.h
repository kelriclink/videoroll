#ifndef VR_RECOVERY_OWNERSHIP_NATIVE_CLEANUP_H
#define VR_RECOVERY_OWNERSHIP_NATIVE_CLEANUP_H

#include "videoroll/cleanup_stage.h"

typedef enum {
    VR_NC_HELD, VR_NC_SCHEDULED, VR_NC_REPLAYED, VR_NC_COMMIT_UNKNOWN
} vr_nc_outcome;

/* Isolated fixture only: no admission, configuration or filesystem access.
 * On false, the outcome is HELD except after an uncertain commit. */
bool vr_native_cleanup_fixture(vr_db_pool *, const vr_cleanup_claim *,
                               const atomic_bool *, vr_nc_outcome *, vr_error *);

#endif
