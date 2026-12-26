#ifndef VIDEOROLL_V2_PUBLISH_UNKNOWN_DRAFT_H
#define VIDEOROLL_V2_PUBLISH_UNKNOWN_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>

typedef struct vr_v2_publish_unknown_owner vr_v2_publish_unknown_owner;
typedef enum {
    VR_V2_PUBLISH_UNKNOWN_HELD = 0,
    VR_V2_PUBLISH_UNKNOWN_PREWRITE,
    VR_V2_PUBLISH_UNKNOWN_ROLLBACK_UNCONFIRMED,
    VR_V2_PUBLISH_UNKNOWN_COMMIT_UNKNOWN,
    VR_V2_PUBLISH_UNKNOWN_COMMITTED_READBACK_HELD,
    VR_V2_PUBLISH_UNKNOWN_COMMITTED
} vr_v2_publish_unknown_outcome;

/* Decoded native UnknownResolution only. accepted=true is supported only for qualified
 * standalone nonparallel no-linked-publish settlement; others held. No mint/route/auth integration.
 * NULL external ID means JSON null; evidence byte length excludes terminator.
 * All output storage must start empty. One-use private owner. */
unsigned int vr_v2_publish_unknown_resolve_draft(
    vr_db_pool *db, vr_v2_publish_unknown_owner *owner, const char *job_id,
    bool accepted, const char *external_id, size_t external_len,
    const char *evidence, size_t evidence_len, const atomic_bool *cancel,
    vr_v2_publish_unknown_outcome *outcome, char **response,
    size_t *response_length, vr_error *error);
#endif
