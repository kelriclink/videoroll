#ifndef VIDEOROLL_PUBLISH_REVIEW_H
#define VIDEOROLL_PUBLISH_REVIEW_H

#include "videoroll/db.h"
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"

#include <stddef.h>
#include <stdatomic.h>

int vr_publish_review_read(vr_db_pool *database, const char *storage_root,
                           const char *task_id, char **response,
                           size_t *response_length, vr_error *error);

int vr_publish_review_run(vr_db_pool *database,const char *storage_root,const char *task_id,
    const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
/* Internal adapter boundary, never supplied by an HTTP body. A qualified
 * transport implementation (B92 or later) must enforce vetted HTTPS identity,
 * byte/timeout/cancel budgets, real terminal outcome, no retries and transfer
 * ownership of envelope to caller. false means local/unqualified failure,
 * not an observed provider error. Existing HTTP route passes no adapter.
 * Non-NULL adapter entry is hard-off unless a separate reviewed build
 * explicitly defines VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT=1.
 * No repository target sets it. */
typedef bool (*vr_review_transport)(void *context,const vr_model_provider *provider,
    const char *body,size_t length,size_t response_max,uint64_t timeout_ms,
    const atomic_bool *cancel,vr_model_result *result,vr_error *error);
int vr_publish_review_run_with_transport(vr_db_pool *database,const char *storage_root,
    const char *task_id,const char *body,size_t length,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,char **response,
    bool *plain_error,vr_error *error);
/* Exact direct typed metadata force=false review, not task-action
 * force=true. Hard-off unless separate qualified bridge gate enabled.
 * Success means only review allows this snapshot (disabled or approved). */
int vr_publish_review_ensure_approved(vr_db_pool *db,const char *storage_root,const char *task,
    const char *typed_snapshot,const atomic_bool *cancel,vr_review_transport transport,
    void *transport_context,vr_error *error);
#endif
