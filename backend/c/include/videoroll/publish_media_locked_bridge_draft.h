#ifndef VR_PUBLISH_MEDIA_LOCKED_BRIDGE_DRAFT_H
#define VR_PUBLISH_MEDIA_LOCKED_BRIDGE_DRAFT_H
#include "videoroll/publish_media_evidence_draft.h"
#include "videoroll/publish_all_prepare_draft.h"
/* Internally bind only existing opaque media scope minted by trusted
 * process authority. Never accepts a request path/root/credential or
 * unqualified context boolean. Account/model operators remain separate. */
int vr_publish_media_locked_verify_draft(const vr_publish_all_proof_adapters *,const char *task,const atomic_bool *,vr_error *);
int vr_publish_media_locked_runtime_verify_draft(const vr_publish_all_proof_adapters *,vr_db_pool *,const vr_config *,
    const char *task,const atomic_bool *,vr_error *);
int vr_publish_manual_locked_admit_draft(vr_db_pool *,const vr_config *,const char *task,const char *body,size_t length,
    vr_publish_media_scope *,const vr_publish_all_proof_adapters *account_review,const atomic_bool *,char **,vr_error *);
int vr_publish_media_bind_locked_draft(vr_publish_all_proof_adapters *,vr_publish_media_scope *,vr_error *);
#endif
