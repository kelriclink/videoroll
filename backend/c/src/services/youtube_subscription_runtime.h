#ifndef VR_PRIVATE_YOUTUBE_SUBSCRIPTION_RUNTIME_H
#define VR_PRIVATE_YOUTUBE_SUBSCRIPTION_RUNTIME_H

#include "videoroll/youtube_source_provider_result.h"

/* Internal selected-worker API. The opaque owner borrows the DB pool and the
 * stop token. The worker serializes calls on each claim; owner, pool and stop
 * token outlive all claims. Free a claim with vr_youtube_subscription_free.
 * No route/manual/fixture claim is accepted by these entry points. */
typedef struct vr_subscription_worker vr_subscription_worker;
vr_youtube_subscription_result vr_subscription_worker_list(const vr_subscription_worker *,
    vr_youtube_subscription_ids *,vr_error *);
vr_youtube_subscription_result vr_subscription_worker_claim(const vr_subscription_worker *,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **,vr_error *);
/* Direct-only startup owner scope. PAUSED and PROXY are positive settings
 * observations; HELD/ERROR never authorize another provider or a retry.
 * The scoped claim revalidates settings atomically with the durable lease. */
typedef enum {
    VR_SUB_SCOPE_HELD=0, VR_SUB_SCOPE_READY, VR_SUB_SCOPE_SKIPPED,
    VR_SUB_SCOPE_PAUSED, VR_SUB_SCOPE_PROXY, VR_SUB_SCOPE_ERROR
} vr_subscription_scope_result;
vr_subscription_scope_result vr_subscription_worker_list_direct(const vr_subscription_worker *,
    vr_youtube_subscription_ids *,vr_error *);
vr_subscription_scope_result vr_subscription_worker_claim_direct(const vr_subscription_worker *,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **,vr_error *);
/* This stronger claim is required for the real flat provider. It pins the
 * supported cookie-free settings through RSS, intake and settlement. The
 * trusted startup binary must be absolute and the worker exclusively reaps
 * its children (default SIGCHLD). No process-global environment mutation. */
vr_subscription_scope_result vr_subscription_worker_claim_direct_flat(const vr_subscription_worker *,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **,vr_error *);
/* Consume the current PRIMARY or SHORTS tab. Only OK/FAILED advance; abandon
 * the claim on HELD/INTERNAL. Never submit flat_attempt on this claim. */
vr_source_provider_outcome vr_subscription_worker_execute_direct_flat(const vr_subscription_worker *,
    vr_youtube_subscription_due *,vr_error *);
bool vr_subscription_worker_direct_claim_valid(const vr_subscription_worker *,
    vr_youtube_subscription_due *,vr_error *);
bool vr_subscription_worker_view(const vr_subscription_worker *,const vr_youtube_subscription_due *,
    vr_youtube_subscription_intent *);
bool vr_subscription_worker_renew(const vr_subscription_worker *,vr_youtube_subscription_due *,vr_error *);
/* Takes decoder results from a separately qualified flat provider, not input
 * from settings/routes. The RSS phase cannot be driven by this function. */
bool vr_subscription_worker_flat_attempt(const vr_subscription_worker *,vr_youtube_subscription_due *,
    vr_youtube_subscription_phase,bool,const vr_youtube_subscription_item *,size_t,vr_error *);
/* An OK/FAILED result has been applied, even if FAILED is terminal. HELD
 * never settles an RSS phase; a claim that started RSS cannot try it again. */
vr_source_provider_outcome vr_subscription_worker_execute_direct_rss(const vr_subscription_worker *,
    vr_youtube_subscription_due *,vr_error *);
vr_youtube_subscription_finish_outcome vr_subscription_worker_finish(const vr_subscription_worker *,
    vr_youtube_subscription_due *,char **,size_t *,vr_error *);
#endif
