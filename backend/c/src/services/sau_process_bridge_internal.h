#ifndef VR_SAU_PROCESS_BRIDGE_INTERNAL_H
#define VR_SAU_PROCESS_BRIDGE_INTERNAL_H
#include "videoroll/sau_process_draft.h"
#if defined(VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER == 1
/* Isolated recovery before one claim. Caller owns the resulting proof. */
bool vr_sau_publish_next_observed_draft(vr_db_pool *,const char *marker,unsigned timeout,
    const atomic_bool *,vr_sau_draft_claim_result *,vr_sau_draft_work *,vr_sau_worker_claim_proof **,vr_error *);

/* Synchronous, isolated direct-publish iteration. simulate receives the exact
 * committed start marker and may run only a contained mock, never a browser
 * or an unreaped child. HELD never authorizes re-dispatch of a claimed job. */
typedef enum {
    VR_SAU_STEP_HELD, VR_SAU_STEP_IDLE, VR_SAU_STEP_ACK,
    VR_SAU_STEP_REJECTED, VR_SAU_STEP_SETTLED,
    /* Start marker committed or commit uncertain, no confirmed settlement.
     * Stop dispatch; let the exact lease owner or expiry recovery settle it. */
    VR_SAU_STEP_VERIFY
} vr_sau_step_result;
typedef struct {
    vr_sau_worker_preflight preflight;
    bool (*simulate)(void *, const vr_sau_draft_work *, const char *started_at, vr_error *);
    vr_sau_worker_observer observe;
    void *context;
} vr_sau_step_ops;
vr_sau_step_result vr_sau_publish_step_draft(vr_db_pool *, const char *marker, unsigned timeout,
    const vr_sau_step_ops *, const atomic_bool *cancel, vr_error *);
#endif
/* New independent registry issuer deliberately absent. Existing B106,
 * B128 and B150 public draft entry behavior remains unchanged. */
typedef bool (*vr_sau_claim_capture_hook)(void *,vr_db_transaction *,const char *,const vr_sau_draft_work *,vr_error *);
bool vr_sau_publish_claim_with_capture_draft(vr_db_pool *,bool,const char *,unsigned,const atomic_bool *,
    vr_sau_draft_claim_result *,vr_sau_draft_work *,vr_sau_claim_capture_hook,void *,vr_error *);
bool vr_sau_worker_started_snapshot_draft(vr_sau_worker_claim_proof *,vr_sau_worker_claim_view *,const char **started,vr_error *);
typedef struct vr_sau_refresh_commit_proof vr_sau_refresh_commit_proof;
typedef bool (*vr_sau_refresh_write_hook)(void *,vr_db_transaction *,const vr_sau_worker_claim_view *,const char *started,vr_error *);
bool vr_sau_worker_finish_with_refresh_draft(vr_db_pool *,const char *,vr_sau_worker_claim_proof *,
    vr_sau_worker_observer,void *,vr_sau_refresh_write_hook,void *,vr_sau_refresh_commit_proof **,const atomic_bool *,vr_error *);
bool vr_sau_worker_consume_refresh_commit_draft(vr_sau_refresh_commit_proof *,const vr_sau_worker_claim_view *,const char *started,vr_error *);
void vr_sau_worker_refresh_commit_free(vr_sau_refresh_commit_proof *);
/* Synchronous private borrowed dbplain payload, never raw output DTO. */
typedef bool (*vr_sau_refresh_consumer)(void *,const char *canonical,size_t length,vr_error *);
bool vr_sau_canonical_process_consume_private(const unsigned char *,size_t,vr_sau_refresh_consumer,void *,vr_error *);
bool vr_sau_process_consume_refresh_draft(vr_sau_process_draft *,const vr_sau_worker_claim_view *,const char *started,
    vr_sau_refresh_consumer,void *,vr_error *);
bool vr_sau_process_refresh_committed_draft(vr_sau_process_draft *,const vr_sau_worker_claim_view *,const char *started,vr_sau_refresh_commit_proof *,vr_error *);
#endif
