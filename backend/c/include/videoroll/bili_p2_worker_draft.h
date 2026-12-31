#ifndef VIDEOROLL_BILI_P2_WORKER_DRAFT_H
#define VIDEOROLL_BILI_P2_WORKER_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct vr_bili_p2_worker vr_bili_p2_worker;
typedef struct {
    const char *publish,*task,*dubbing,*key,*title,*state,*claimed_at,*updated_at;
    const char *filename,*operator_evidence;
    int64_t aid,cid;int32_t attempt;bool historical;
    /* Borrowed only by the synchronous native upload callback. */
    vr_bili_p2_worker *upload_owner;
} vr_bili_p2_claim_view;
/* Actual authority must mint all three: exact runtime, source+selected
 * credential ownership, and actual authenticated provider observations. */
typedef struct {int64_t aid,original_cid;char bvid[33];bool historical;} vr_bili_p2_source_proof;
typedef struct {int64_t aid,p1_cid,p2_cid;unsigned pages;char bvid[33];} vr_bili_p2_owner_observation;
typedef enum { VR_BILI_P2_OWNER_INITIAL,VR_BILI_P2_OWNER_BEFORE_EDIT,VR_BILI_P2_OWNER_AFTER_EDIT } vr_bili_p2_owner_stage;
typedef enum { VR_BILI_P2_WIRE_NO_EFFECT,VR_BILI_P2_WIRE_OK,VR_BILI_P2_WIRE_UNCERTAIN } vr_bili_p2_wire_result;
typedef struct {
    vr_bili_p2_wire_result result;int64_t cid;char filename[201];
} vr_bili_p2_upload_observation;
typedef struct {
    vr_bili_p2_wire_result result;bool has_rejection_code;int64_t rejection_code;
} vr_bili_p2_edit_observation;
typedef struct {
    bool (*current_actor)(void *,const char *marker,vr_error *);
    bool (*prepare)(void *,const vr_bili_p2_claim_view *,vr_bili_p2_source_proof *,vr_error *);
    bool (*current_source)(void *,const vr_bili_p2_claim_view *,const vr_bili_p2_source_proof *,vr_error *);
    bool (*observe_owner)(void *,const vr_bili_p2_claim_view *,vr_bili_p2_owner_stage,vr_bili_p2_owner_observation *,vr_error *);
    /* A false return after arming invalidates the entire observation. A live
     * historical claim records unknown, never NO_EFFECT or a partial ACK. */
    bool (*observe_upload)(void *,const vr_bili_p2_claim_view *,vr_bili_p2_upload_observation *,vr_error *);
    bool (*observe_edit)(void *,const vr_bili_p2_claim_view *,vr_bili_p2_edit_observation *,vr_error *);
    void *context;
    /* Local-only opt-in. Root is borrowed across WAIT; the callback reads
     * the borrowed verified fd synchronously at offset zero, never by path. */
    const char *local_storage_root;
    bool (*observe_local_upload)(void *,const vr_bili_p2_claim_view *,int,uint64_t,vr_bili_p2_upload_observation *,vr_error *);
} vr_bili_p2_worker_operator;
typedef struct {double base,step,cap;} vr_bili_p2_gate_config;
typedef enum {VR_P2_WORKER_HELD,VR_P2_WORKER_EMPTY,VR_P2_WORKER_READY,VR_P2_WORKER_WAIT,
    VR_P2_WORKER_SETTLED,VR_P2_WORKER_SETTLED_RETAINED,VR_P2_WORKER_UNKNOWN_RETAINED} vr_bili_p2_worker_result;
/* One historical append only. Start with *pending == NULL. WAIT returns the
 * sole continuation (same DB, marker and operator context must remain live);
 * call again after wait_ms. All other results consume it. Single owner, no
 * concurrent/reentrant use. UNKNOWN_RETAINED means stop, never retry effects.
 * No transport or production authority is provided. Uses Rust gate defaults. */
typedef struct vr_bili_p2_pending vr_bili_p2_pending;
vr_bili_p2_worker_result vr_bili_p2_historical_step(vr_db_pool *,const char *marker,
    const vr_bili_p2_worker_operator *,const atomic_bool *,vr_bili_p2_pending **pending,
    unsigned *wait_ms,vr_error *);
/* Shutdown while waiting: free local memory only. Do not release the claim,
 * media pin or upload receipt; stale recovery owns the durable outcome. */
void vr_bili_p2_historical_abandon(vr_bili_p2_pending **pending);

/* No transport/callback issuer is supplied. Hard OFF before DB/callback.
 * Existing output owner may never be overwritten or replayed. */
vr_bili_p2_worker_result vr_bili_p2_worker_claim_draft(vr_db_pool *,const char *,const vr_bili_p2_worker_operator *,
    const atomic_bool *,vr_bili_p2_worker **,vr_error *);
vr_bili_p2_worker_result vr_bili_p2_worker_initial_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
/* Reserves exactly one immediate stage slot or returns bounded wait hint.
 * Original gate defaults: upload45/15/180 submit20/8/90; settings must
 * have been qualified from trusted deployment config by the actor. */
vr_bili_p2_worker_result vr_bili_p2_worker_reserve_draft(vr_bili_p2_worker *,bool upload,const vr_bili_p2_gate_config *,
    const atomic_bool *,unsigned *wait_ms,vr_error *);
/* One-use exact upload permission and observation; NO upload call here. */
bool vr_bili_p2_worker_arm_upload_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
vr_bili_p2_worker_result vr_bili_p2_worker_upload_receipt_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
/* Second actual owner read BEFORE durable submitting marker. */
vr_bili_p2_worker_result vr_bili_p2_worker_before_edit_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
bool vr_bili_p2_worker_arm_edit_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
/* Edit ACK alone cannot settle published; exact after-owner CID required. */
vr_bili_p2_worker_result vr_bili_p2_worker_edit_receipt_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
vr_bili_p2_worker_result vr_bili_p2_worker_fail_draft(vr_bili_p2_worker *,const atomic_bool *,vr_error *);
/* count must be zero-initialized; preserve prior receipt. False requires caller to stop its actor; commit may be ambiguous. No replay. */
bool vr_bili_p2_worker_expire_draft(vr_db_pool *,const char *,const vr_bili_p2_worker_operator *,const atomic_bool *,size_t *,vr_error *);
bool vr_bili_p2_worker_close_draft(vr_bili_p2_worker **,vr_error *);
#endif
