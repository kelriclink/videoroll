#ifndef VR_DYNAMIC_PUBLISH_PROFILE_DRAFT_H
#define VR_DYNAMIC_PUBLISH_PROFILE_DRAFT_H
#include "videoroll/publish_all_prepare_draft.h"
/* Internal source policy, never a wire/request receipt. Direct Bili/remote
 * and mixed are distinct original Executor branches. */
typedef enum {VR_AUTO_SKIP,VR_AUTO_DIRECT_BILI,VR_AUTO_REMOTE,VR_AUTO_MIXED} vr_auto_publish_branch;
typedef struct {bool enabled;size_t count;const char *targets[4];} vr_auto_publish_selection;
int vr_auto_publish_select_draft(const char *profile,const char *overrides,
    vr_auto_publish_selection *,vr_error *);
vr_auto_publish_branch vr_auto_publish_branch_draft(const vr_auto_publish_selection *,bool mixed_enabled,bool native_bili_allowed);
/* Trusted runtime callback must resolve exact latest metadata key, bound
 * descriptor and source uploader (not channel), original automatic_draft
 * optional content-analysis/saved-or-source rules. No provider adapter
 * installed here. Outputs owned UTF-8 JSON and uploader strings. */
typedef int (*vr_auto_publish_metadata_draft)(void *,const vr_publish_auto_parent *,
    bool has_bili,const char *metadata_key,const atomic_bool *,char **metadata,char **uploader,vr_error *);
/* Only original fixed tag resolver, not arbitrary provider URL. Receives
 * validated source kind, typeid/title/desc and explicit tags (JSON array).
 * Returns owned tag array, including original observed fallback. */
typedef int (*vr_auto_publish_tags_draft)(void *,const vr_publish_auto_parent *,
    uint32_t typeid_value,const char *title,const char *desc,bool external,
    const char *explicit_tags,const atomic_bool *,char **tags,vr_error *);
/* Prepared payload and evidence, not admission or a StageOutcome. Caller
 * must repeat exact snapshot and media/account proof before B118 atomic
 * admission, including generation/config/profile stability. */
typedef struct {vr_auto_publish_branch branch;char *body,*snapshot,*p2_key;char p2_job[37],p2_digest[65];} vr_auto_profile_prepared;
void vr_auto_profile_prepared_clear(vr_auto_profile_prepared *);
int vr_auto_profile_prepare_draft(vr_db_pool *,const vr_publish_auto_parent *,
    bool mixed_enabled,bool native_bili_allowed,vr_auto_publish_metadata_draft,vr_auto_publish_tags_draft,void *,
    const atomic_bool *,vr_auto_profile_prepared *,vr_error *);
/* Whole mixed admission orchestration source. Only returns a real B118
 * receipt after exact precommit parent/policy/P2 and trusted media proof;
 * skip/direct/remote are separate scheduler branches, never fake batches. */
int vr_auto_profile_admit_draft(vr_db_pool *,const vr_config *,const vr_publish_auto_parent *,
    bool mixed_enabled,bool native_bili_allowed,vr_auto_publish_metadata_draft,vr_auto_publish_tags_draft,void *,
    const vr_publish_all_proof_adapters *,const atomic_bool *,
    vr_auto_publish_branch *,char **response,vr_error *);
#endif
