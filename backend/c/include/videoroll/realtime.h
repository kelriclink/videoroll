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

#endif
