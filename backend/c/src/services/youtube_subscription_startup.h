#ifndef VR_PRIVATE_YOUTUBE_SUBSCRIPTION_STARTUP_H
#define VR_PRIVATE_YOUTUBE_SUBSCRIPTION_STARTUP_H

#include "youtube_subscription_runtime.h"
/* Only the startup code for the explicitly selected C subscription role may
 * call this. source_scanner_enabled can suppress that authority, not create
 * it. Do not call from API/HTTP handlers, DB settings, or draft operators. */
vr_subscription_worker *vr_subscription_worker_create(vr_db_pool *,const vr_config *,
    const atomic_bool *stop,vr_error *);
void vr_subscription_worker_destroy(vr_subscription_worker *);
#endif
