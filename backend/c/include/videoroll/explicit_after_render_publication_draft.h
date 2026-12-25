#ifndef VIDEOROLL_EXPLICIT_AFTER_RENDER_PUBLICATION_DRAFT_H
#define VIDEOROLL_EXPLICIT_AFTER_RENDER_PUBLICATION_DRAFT_H
#include "videoroll/publish_all_prepare_draft.h"
/* Internal WorkItem result, not an HTTP body. B118 atomically commits
 * awaiting state and ticket; caller MUST NOT repeat scheduler.awaiting.
 * Hold if the committed state cannot be read back; do not re-admit. */
typedef struct {
    char batch_id[37],ticket[64];
    bool already_awaiting,commit_uncertain;
} vr_after_render_receipt;
/* Stored configuration is authoritative: no raw publication payload or
 * preverified digest supplied by caller. Exact trusted scheduler WorkItem
 * and explicit proof adapters only. Hard-off; no target enables it. */
int vr_explicit_after_render_publish_draft(vr_db_pool *,const vr_config *,const vr_publish_auto_parent *,
    const vr_publish_all_proof_adapters *,const atomic_bool *,vr_after_render_receipt *,vr_error *);
#endif
