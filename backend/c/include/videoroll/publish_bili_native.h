#ifndef VIDEOROLL_PUBLISH_BILI_NATIVE_H
#define VIDEOROLL_PUBLISH_BILI_NATIVE_H

#include "videoroll/bilibili_worker_wire_bridge.h"

/* Synchronous scheduler-only direct publication. The WorkItem and all
 * prerequisites are borrowed for this call. Their issuer is not a route,
 * client, or arbitrary job callback. This supplies no production authority.
 * CONFIRMED_SETTLED requires a typed platform receipt and confirmed DB
 * commit. Both UNKNOWN results are non-replayable; recover or verify the
 * original operation instead. HELD is not permission to retry an already
 * started operation or to select a fallback publisher. */
vr_bili_worker_bridge_result vr_publish_bili_native_execute(vr_db_pool *,
    const vr_config *, const char *marker, const vr_bili_worker_item *,
    const vr_bili_worker_wire_prerequisites *, const atomic_bool *, vr_error *);

#endif
