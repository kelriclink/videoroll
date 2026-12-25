#ifndef VIDEOROLL_REALTIME_H
#define VIDEOROLL_REALTIME_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/system_resource_runtime.h"
#include <libwebsockets.h>
#include <stdatomic.h>
typedef struct vr_realtime vr_realtime;
typedef struct vr_realtime_session vr_realtime_session;
/* One orchestrator owner. Workers never access a wsi. Destroy after LWS
 * has closed all sessions, before destroying the resources/DB. */
vr_realtime *vr_realtime_create(const vr_config *,vr_db_pool *,vr_resource_runtime *);
void vr_realtime_destroy(vr_realtime *);
/* Confirm only the canonical V1 path; reject unsupported upgrades as HTTP. */
int vr_realtime_http_confirm(vr_realtime *,struct lws *);
int vr_realtime_filter(vr_realtime *,struct lws *,vr_realtime_session **);
int vr_realtime_established(struct lws *,vr_realtime_session *);
int vr_realtime_receive(struct lws *,vr_realtime_session *,const void *,size_t);
int vr_realtime_timer(struct lws *,vr_realtime_session *);
int vr_realtime_writeable(struct lws *,vr_realtime_session *);
void vr_realtime_close(vr_realtime_session **);

/* B177 source-only V2 pre-upgrade worker/loop handoff. No private request
 * constructor/registrar, no active listener or socket access. Worker returns
 * 401 before upgrade or an opaque one-use 101 PLAN (not a wire status).
 * Only same request/connection/generation may consume, on serialized loop;
 * normal established/timer then sends original 4401/4403 or ready if valid.
 * Owner holds r/config/db/request until worker and permit/session settled. */
typedef struct vr_realtime_v2_request vr_realtime_v2_request;
typedef struct vr_realtime_v2_permit vr_realtime_v2_permit;
unsigned vr_realtime_v2_prepare(vr_realtime *,vr_realtime_v2_request *,int64_t deadline,
    const atomic_bool *,vr_realtime_v2_permit **);
/* Fixed H1 response PLAN only. The listener must confirm the actual wire
 * write before established/timer. Empty output required; no extensions or
 * subprotocol negotiated. Fixed fields Upgrade: websocket, Connection:
 * Upgrade; accept contains exactly 28 base64 bytes plus NUL. */
typedef struct { unsigned status; char accept[29]; } vr_realtime_v2_upgrade_plan;
bool vr_realtime_v2_claim(vr_realtime *,vr_realtime_v2_request *,vr_realtime_v2_permit **,
    const atomic_bool *,vr_realtime_session **,vr_realtime_v2_upgrade_plan *);
void vr_realtime_v2_permit_discard(vr_realtime_v2_permit **);

#endif
