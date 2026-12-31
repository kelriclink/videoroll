#ifndef VIDEOROLL_ARTIFACT_COMMIT_H
#define VIDEOROLL_ARTIFACT_COMMIT_H

#include "videoroll/db.h"

#include <errno.h>
#include <stdio.h>
#include <unistd.h>

typedef enum {
    /* Also the initial state: no COMMIT has been sent. */
    VR_ARTIFACT_ABORTED = 0,
    VR_ARTIFACT_COMMITTED,
    VR_ARTIFACT_UNKNOWN
} vr_artifact_commit_outcome;

/* Run only after syncing the file and its final namespace. Do not turn an
 * unknown result into an abort based on a fresh read: COMMIT may still be
 * in flight. Log the attempted identity for later reconciliation. */
static inline vr_artifact_commit_outcome vr_artifact_commit(
    vr_db_transaction **tx, const char *asset_id, const char *key, vr_error *error) {
    bool unknown = false;
    vr_db_transaction *committing = *tx;
    *tx = NULL;
    if (vr_db_transaction_commit_checked(committing, &unknown, error))
        return VR_ARTIFACT_COMMITTED;
    if (!unknown) return VR_ARTIFACT_ABORTED;
    if (asset_id != NULL && key != NULL)
        fprintf(stderr, "artifact COMMIT unconfirmed: asset_id=%s storage_key=%s; retaining file\n",
                asset_id, key);
    return VR_ARTIFACT_UNKNOWN;
}

static inline bool vr_artifact_sync(int fd) {
    int result;
    do { result = fsync(fd); } while (result < 0 && errno == EINTR);
    return result == 0;
}

#endif
