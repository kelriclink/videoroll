#ifndef VIDEOROLL_PUBLISH_ALL_PREPARE_DRAFT_H
#define VIDEOROLL_PUBLISH_ALL_PREPARE_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/publish_review.h"
#include "videoroll/publish_prepared_admission.h"
#include <stdatomic.h>
/* Internal adapters supplied by a separately qualified runtime only.
 * No HTTP field can set these proofs. A successful media probe covers
 * exact shared root, regular nonempty owned descriptors/ffprobe; account
 * check covers original SAU sidecar account DTO, generic review uses
 * exact original social metadata force=false. No callback is installed. */
typedef struct {
    int (*media_probe)(void *,const vr_config *,const char *task,const char *video,const char *cover,
                       bool mixed,const atomic_bool *,vr_error *);
    int (*social_account)(void *,const vr_config *,const char *platform,const char *account,const atomic_bool *,vr_error *);
    int (*social_review)(void *,vr_db_pool *,const vr_config *,const char *task,const char *meta,const atomic_bool *,vr_error *);
    vr_review_transport bili_review_transport;
    void *context;
} vr_publish_all_proof_adapters;
/* Actual typed preparation orchestration source; no HTTP call/route.
 * Default hard-off until every original adapter and trust fence is
 * independently qualified; no repository target enables the macro. */
int vr_publish_all_prepare_draft(vr_db_pool *,const vr_config *,const char *task,
    const char *body,size_t length,const vr_publish_all_proof_adapters *,const atomic_bool *,char **response,vr_error *);
bool vr_publish_all_task_key_draft(const char *task,const char *key);
/* Automatic orchestration only from trusted exact WorkItem verifier.
 * Recheck observes upstream original/raw/render proof after preparation
 * immediately before B118 locks/commits the parent. No HTTP caller. */
typedef int (*vr_publish_auto_recheck)(void *,const vr_publish_auto_parent *,const atomic_bool *,vr_error *);
int vr_publish_all_prepare_auto_draft(vr_db_pool *,const vr_config *,const vr_publish_auto_parent *,
    const char *body,size_t length,const vr_publish_all_proof_adapters *,vr_publish_auto_recheck,void *,
    const atomic_bool *,char **response,vr_error *);
#endif
