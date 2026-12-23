#ifndef VIDEOROLL_EGRESS_RESOLVER_STAGE_H
#define VIDEOROLL_EGRESS_RESOLVER_STAGE_H
#include "videoroll/egress_policy.h"
#include <stdint.h>

/* OFFLINE ONLY. Resolver callback is supplied by test fixture. This module
 * does not resolve or dial anything; it is not linked into the server. */
typedef struct vr_egress_resolver_pool vr_egress_resolver_pool;
typedef struct vr_egress_resolver_job vr_egress_resolver_job;
typedef enum {
    VR_EGRESS_RESOLVE_PENDING=0,
    VR_EGRESS_RESOLVE_OK,
    VR_EGRESS_RESOLVE_DENIED,
    VR_EGRESS_RESOLVE_FAILED,
    VR_EGRESS_RESOLVE_BUSY,
    VR_EGRESS_RESOLVE_TIMEOUT,
    VR_EGRESS_RESOLVE_CANCELLED,
    VR_EGRESS_RESOLVE_STOPPING
} vr_egress_resolve_state;

/* Caller-provided fixture MUST honor output capacity; return false for
 * resolution failure, or return the actual count (including excessive
 * counts, which policy rejects). It may block. Argument lives until pool
 * has drained; never pass an HTTP connection/session pointer. */
typedef bool (*vr_egress_resolver_fixture)(const char *host,uint16_t port,
    struct sockaddr_storage *answers,size_t capacity,size_t *count,void *argument);

int64_t vr_egress_resolver_now_ms(void);
vr_egress_resolver_pool *vr_egress_resolver_pool_create(unsigned int capacity,
    vr_egress_resolver_fixture,void *argument);
/* Nonblocking admission. PENDING/OK provide a caller-owned job; all other
 * results provide NULL. Uses one shared absolute monotonic deadline (at
 * most 60s from admission). Valid literal addresses require no callback. */
vr_egress_resolve_state vr_egress_resolver_submit(vr_egress_resolver_pool *,
    const vr_egress_target *,int64_t deadline_ms,vr_egress_resolver_job **);
/* Nonblocking poll. Only OK returns a selected binary address; all other
 * statuses clear output. A selected candidate does NOT authorize dialing. */
vr_egress_resolve_state vr_egress_resolver_poll(vr_egress_resolver_job *,
    struct sockaddr_storage *selected,vr_egress_rejection *);
void vr_egress_resolver_cancel(vr_egress_resolver_job *);
/* Drop caller ref and cancel pending work. Worker retains independent ref
 * and actual slot until its callback has REALLY returned. */
void vr_egress_resolver_job_release(vr_egress_resolver_job *);
unsigned int vr_egress_resolver_inflight(vr_egress_resolver_pool *);
/* Pool owner serializes shutdown/destruction against future API callers.
 * Stop cancels active jobs and refuses new work. Drain may time out; never
 * free a pool/callback argument until drain succeeds. */
void vr_egress_resolver_pool_stop(vr_egress_resolver_pool *);
bool vr_egress_resolver_pool_drain(vr_egress_resolver_pool *,int64_t deadline_ms);
bool vr_egress_resolver_pool_destroy(vr_egress_resolver_pool *);
#endif
