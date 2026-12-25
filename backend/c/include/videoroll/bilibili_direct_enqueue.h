#ifndef VIDEOROLL_BILIBILI_DIRECT_ENQUEUE_H
#define VIDEOROLL_BILIBILI_DIRECT_ENQUEUE_H
#include "videoroll/config.h"
#include "videoroll/publish_review.h"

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
#endif
