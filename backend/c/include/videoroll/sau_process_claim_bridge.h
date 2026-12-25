#ifndef VR_SAU_PROCESS_CLAIM_BRIDGE_H
#define VR_SAU_PROCESS_CLAIM_BRIDGE_H
#include "videoroll/sau_process_draft.h"
#include "videoroll/config.h"
/* Actual registry/containment issuer absent; this source bridge is
 * independently hard-false before claim/DB/credential/FS/process. */
typedef struct {
    int executable_fd,cwd_fd,cookies_fd;
    struct stat executable,cwd,cookies;
} vr_sau_private_runtime;
typedef struct {
    bool (*runtime)(void *,const vr_sau_worker_claim_view *,vr_sau_private_runtime *,const atomic_bool *,vr_error *);
    /* Release borrowed handles after exact dup; exclusive private runtime
     * lock/ownership must survive until process and credential cleanup. */
    void (*release_runtime_handles)(void *,vr_sau_private_runtime *);
    bool (*exclusive_actor)(void *,const vr_sau_worker_claim_view *,const atomic_bool *,vr_error *);
    bool (*attach_child)(void *,pid_t,const vr_sau_worker_claim_view *,vr_error *);
    bool (*claim_reaper)(void *,const vr_sau_worker_claim_view *,void **,vr_error *);
    bool (*check_reaper)(void *,void *,const vr_sau_worker_claim_view *,vr_error *);
    void (*release_reaper)(void *,void *);
    bool (*prove_cleanup)(void *,pid_t,const vr_sau_worker_claim_view *,vr_error *);
    void *context;
} vr_sau_process_bridge_operator;
typedef struct vr_sau_process_bridge_retained vr_sau_process_bridge_retained;
typedef enum {VR_SAU_BRIDGE_HELD,VR_SAU_BRIDGE_EMPTY,VR_SAU_BRIDGE_ACK,VR_SAU_BRIDGE_BEFORE_SETTLED,
    VR_SAU_BRIDGE_OBSERVED_SETTLED,VR_SAU_BRIDGE_SETTLED_CLEANUP_RETAINED,VR_SAU_BRIDGE_UNKNOWN_RETAINED} vr_sau_process_bridge_result;
/* retained must be NULL-initialized. An uncertain process/cookie proof may
 * remain owned by caller for explicit reconciliation, never blind retry.
 * OBSERVED_SETTLED is never a verified publication receipt. */
vr_sau_process_bridge_result vr_sau_process_claim_bridge_draft(vr_db_pool *,const vr_config *,const char *marker,unsigned timeout,
    const vr_sau_process_bridge_operator *,const atomic_bool *,vr_sau_process_bridge_retained **retained,vr_error *);
/* No retry or new launch on retained owner. Close only already safely
 * disposable process state. Keep runtime actor context alive while retained. */
bool vr_sau_process_bridge_retained_close(vr_sau_process_bridge_retained **,vr_error *);
#endif
