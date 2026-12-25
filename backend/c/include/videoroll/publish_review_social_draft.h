#ifndef VIDEOROLL_PUBLISH_REVIEW_SOCIAL_DRAFT_H
#define VIDEOROLL_PUBLISH_REVIEW_SOCIAL_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/publish_review.h"
/* Explicit private fixture context, never populated from HTTP. An
 * independently reviewed wrapper must additionally prove owned PG/socket,
 * exclusive root/descriptor, private recursive mounts and no network routes.
 * No build target defines the enable macro. */
typedef struct {
    vr_db_pool *database;
    const char *marker;
    const char *storage_root;
    unsigned model_port;
} vr_review_fixture_context;
#define VR_REVIEW_FIXTURE_TOKEN "b129-synthetic-review-token-not-real"
bool vr_review_fixture_validate(const vr_review_fixture_context *,const atomic_bool *,vr_error *);
bool vr_review_fixture_transport(void *,const vr_model_provider *,const char *,size_t,size_t,uint64_t,
    const atomic_bool *,vr_model_result *,vr_error *);
/* Exact plain original social metadata Value, never reinterpreted as
 * ArchiveMeta. force=false. No result supplied by an HTTP client. */
int vr_publish_review_social_snapshot_draft(const char *snapshot,char **canonical,vr_error *);
int vr_publish_review_ensure_social_approved(vr_db_pool *,const char *storage_root,const char *task,const char *social_meta,
    const vr_review_fixture_context *,const atomic_bool *,vr_error *);
/* Signature matches B122 social_review adapter, but no production target
 * enables or installs it. */
int vr_publish_social_review_draft(void *,vr_db_pool *,const vr_config *,const char *task,
    const char *meta,const atomic_bool *,vr_error *);
#endif
