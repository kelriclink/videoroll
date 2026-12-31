#ifndef VIDEOROLL_BILIBILI_WORKER_WIRE_BRIDGE_H
#define VIDEOROLL_BILIBILI_WORKER_WIRE_BRIDGE_H
#include "videoroll/bilibili_worker_observed_draft.h"
#include "videoroll/config.h"
#include <sys/stat.h>
/* Trusted pre-existing qualified creator/probe operators, no HTTP
 * request callback or raw credential export. Neither supplied here. */
typedef struct {
    bool (*creator_verify)(void *,const vr_bili_worker_view *,const char *binding_sha256,
        const char *typed_meta,const atomic_bool *,vr_error *);
    bool (*video_probe)(void *,int owned_fd,const struct stat *identity,
        const atomic_bool *,vr_error *);
    void *context;
} vr_bili_worker_wire_prerequisites;
/* Direct nonbatch only, explicit private hard-off, receipt-only result.
 * Concrete worker invocation, actor heartbeat and actual adapter
 * qualification not supplied. Never caller-retry after marker attempt. */
typedef enum {VR_BILI_BRIDGE_HELD,VR_BILI_BRIDGE_CONFIRMED_SETTLED,VR_BILI_BRIDGE_UNKNOWN_SETTLED,
    VR_BILI_BRIDGE_UNKNOWN_RETAINED,VR_BILI_BRIDGE_REJECTED_SETTLED} vr_bili_worker_bridge_result;
vr_bili_worker_bridge_result vr_bili_worker_wire_bridge_draft(vr_db_pool *,const vr_config *,const char *marker,
    const vr_bili_worker_item *,const vr_bili_worker_wire_prerequisites *,
    const atomic_bool *,vr_error *);
#endif
