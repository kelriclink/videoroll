#ifndef VIDEOROLL_BILIBILI_DIRECT_ENQUEUE_H
#define VIDEOROLL_BILIBILI_DIRECT_ENQUEUE_H
#include "videoroll/config.h"
#include "videoroll/publish_review.h"
#include "videoroll/publish_media_evidence_draft.h"

/* Formal V1 direct admission. The HTTP caller authenticates and checks the
 * JSON content type. A successful result owns the committed receipt string.
 * No task-action batch creation or worker dispatch. */
int vr_bili_direct_enqueue_v1(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const atomic_bool *cancel,
    char **response,bool *plain_error,vr_error *error);

/* Internal request assembled by the V1 task action after draft selection.
 * Creates a single-target batch and returns the Bilibili receipt with its
 * platform field. An explicit batch is not accepted. */
int vr_bili_task_enqueue_v1(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const atomic_bool *cancel,
    char **response,vr_error *error);

/* Internal direct /bilibili/publish orchestration only. No task-action or
 * mixed/automatic parent semantics. Full input starts at raw original typed
 * DTO, never preverified flags. Hard-off absent independently qualified
 * prepare + bridge (and transport when non-NULL) compile gates. Existing
 * HTTP routes remain unchanged. Effects when someday enabled are only
 * actual original review and atomic durable DB admission; no Worker dispatch. */
int vr_bili_direct_enqueue(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,
    char **response,bool *plain_error,vr_error *error);
/* New distinct direct-only lane. Root-only opaque scope is lazy: the
 * original prior receipt can return without opening media. No implicit
 * task-action batch and no mixed/automatic parent. Caller keeps ownership
 * of scope through commit/uncertainty, response must initially be NULL. */
int vr_bili_direct_enqueue_locked_draft(vr_db_pool *,const vr_config *,vr_publish_media_scope *,
    const char *body,size_t length,const atomic_bool *,vr_review_transport,void *,
    char **response,bool *plain_error,bool *commit_uncertain,vr_error *);
/* Without a separately qualified locked media scope this compatibility
 * trusted entry stays held before any preparation or model work. */
int vr_bili_direct_enqueue_trusted(vr_db_pool *db,const vr_config *cfg,
    const char *body,size_t length,const vr_review_trusted_authority *authority,const atomic_bool *cancel,
    char **response,bool *plain_error,vr_error *error);
/* Trusted review plus the B165 one-transaction media/commit proof. */
int vr_bili_direct_enqueue_trusted_locked_draft(vr_db_pool *,const vr_config *,vr_publish_media_scope *,
    const char *,size_t,const vr_review_trusted_authority *,const atomic_bool *,
    char **,bool *,bool *,vr_error *);
#endif
