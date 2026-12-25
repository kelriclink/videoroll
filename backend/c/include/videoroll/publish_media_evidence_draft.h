#ifndef VR_PUBLISH_MEDIA_EVIDENCE_DRAFT_H
#define VR_PUBLISH_MEDIA_EVIDENCE_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Operator-constructed scope, never request DTO. Exactly one task and
 * immutable configuration, independently qualified probe executable digest,
 * one owner/reaper. No repository target enables this source. */
typedef struct vr_publish_media_scope vr_publish_media_scope;
/* Future private supervisor must mint sole reaper + namespace authority.
 * Deliberately no public constructor/registration or wire representation. */
typedef struct vr_publish_media_process_authority vr_publish_media_process_authority;
typedef enum { VR_MEDIA_FINAL,VR_MEDIA_COVER,VR_MEDIA_DUB,VR_MEDIA_RAW,VR_MEDIA_METADATA } vr_publish_media_kind;
int vr_publish_media_scope_open_draft(vr_db_pool *,const vr_config *,const char *task,
    const char *trusted_ffprobe_sha256,const vr_publish_media_process_authority *,const atomic_bool *,vr_publish_media_scope **,vr_error *);
/* On unconfirmed child cleanup retain scope/identity; caller must hold the lane. */
int vr_publish_media_scope_close_draft(vr_publish_media_scope **,vr_error *);
/* Evidence retained on pinned descriptors until caller closes the scope.
 * Exact original task/asset/media kind and registry proof before any read.
 * Adapter matches B122/B135/B141 shared media callback signature. */
int vr_publish_media_asset_draft(vr_publish_media_scope *,vr_publish_media_kind,const char *key,
    const atomic_bool *,vr_error *);
int vr_publish_media_probe_adapter_draft(void *,const vr_config *,const char *task,const char *video,
    const char *cover,bool mixed,const atomic_bool *,vr_error *);
/* Call only inside the exact caller's final ownership/lease transaction,
 * retaining all locks and scope through commit. Read+lock only; original
 * B118 legacy pin/intent still owns writes. No existing code installs this. */
/* Confirm exact retained descriptor proof, not merely a prior status.
 * expected SHA/size may be absent only where original has none. */
int vr_publish_media_scope_task_draft(vr_publish_media_scope *,const char *task,const atomic_bool *,vr_error *);
int vr_publish_media_require_draft(vr_publish_media_scope *,const char *task,const char *root,
    vr_publish_media_kind,const char *key,const char *expected_sha,uint64_t expected_size,const atomic_bool *,vr_error *);
int vr_publish_media_recheck_tx_draft(vr_publish_media_scope *,vr_db_transaction *,const atomic_bool *,vr_error *);
#endif
