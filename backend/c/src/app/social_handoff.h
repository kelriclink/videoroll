#ifndef VR_APP_SOCIAL_HANDOFF_H
#define VR_APP_SOCIAL_HANDOFF_H

#include "videoroll/config.h"
#include "videoroll/db.h"

/* Private synchronous seam, not a transport or a public worker entry point.
 * The trusted caller owns context and immutable configuration for the tick.
 * post_once receives borrowed path/body and a caller-owned reply buffer; it
 * must not retain pointers, redirect, proxy, retry or invoke other resources.
 * Return an HTTP status and exact raw byte count, or zero on any uncertainty.
 * Only a validated 2xx receipt may establish failure, success or acceptance. */
typedef unsigned (*vr_social_post_once)(void *context, const char *path,
    const char *body, size_t length, char *reply, size_t capacity, size_t *written);

typedef enum {
    VR_HANDOFF_HELD,       /* missing prerequisites or failed preflight */
    VR_HANDOFF_IDLE,       /* paused, busy or no eligible intent */
    VR_HANDOFF_RECORDED,   /* durable accepted / submitted / published / failed */
    VR_HANDOFF_UNKNOWN,    /* durable unknown, keep media pinned */
    VR_HANDOFF_UNRESOLVED, /* DB or commit uncertainty; reconciliation only */
    VR_HANDOFF_STALE       /* lost dispatch ownership; never overwrite/retry */
} vr_social_handoff_result;

vr_social_handoff_result vr_social_handoff_tick(vr_db_pool *pool, const vr_config *config,
    vr_social_post_once post_once, void *context);
bool vr_social_handoff_configured(const vr_config *config);

#endif
