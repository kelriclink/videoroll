#ifndef VIDEOROLL_BILI_P2_RECOVERY_DRAFT_H
#define VIDEOROLL_BILI_P2_RECOVERY_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct {
    const char *publish,*task,*dubbing,*key,*filename,*row_sha;
    int64_t aid,cid;int32_t attempt;bool historical;
} vr_bili_p2_recovery_view;
typedef struct {int64_t aid,first_cid;char bvid[33];bool historical;} vr_bili_p2_recovery_proof;
typedef struct {int64_t aid,p1_cid,p2_cid;unsigned pages;char bvid[33];} vr_bili_p2_recovery_owner;
typedef struct {
    /* Actual actor must prove exact DB, operator authorization, runtime
     * and selected credential identity. Registry issuer absent. */
    bool (*current_actor)(void *,vr_db_pool *,const char *marker,vr_error *);
    bool (*historical_execution)(void *,const vr_bili_p2_recovery_view *,vr_bili_p2_recovery_proof *,vr_error *);
    bool (*native_confirmed)(void *,const vr_bili_p2_recovery_view *,vr_bili_p2_recovery_proof *,vr_error *);
    /* Read-only exact current proof, no row lock/reentry into held tx.
     * Must hold selected credential authority throughout commit. */
    bool (*current_proof)(void *,const vr_bili_p2_recovery_view *,const vr_bili_p2_recovery_proof *,vr_error *);
    bool (*observe_owner)(void *,const vr_bili_p2_recovery_view *,const vr_bili_p2_recovery_proof *,
        vr_bili_p2_recovery_owner *,vr_error *);
    void *context;
} vr_bili_p2_recovery_operator;
typedef enum { VR_P2_RECOVERY_HELD,VR_P2_RECOVERY_INVALID,VR_P2_RECOVERY_NOT_FOUND,VR_P2_RECOVERY_CONFLICT,
    VR_P2_RECOVERY_OK,VR_P2_RECOVERY_COMMITTED_RETAINED,VR_P2_RECOVERY_UNKNOWN_RETAINED } vr_bili_p2_recovery_result;
typedef struct {char publish[37],task[37];bool committed,refs_clean;char *body;} vr_bili_p2_recovery_receipt;
/* Unminted private one-use request token. No constructor or HTTP issuer.
 * Exact DB, operator, marker, request kind and IDs/body or CIDs. Consumed
 * before every observation or DB access; never remint an unknown request. */
typedef struct vr_bili_p2_recovery_ticket vr_bili_p2_recovery_ticket;
/* Dormant typed handler for missing POST .../p2/resolve. No HTTP wiring,
 * no raw ingress, no account/provider implementation. Caller owns body. */
vr_bili_p2_recovery_result vr_bili_p2_resolve_draft(vr_db_pool *,const char *marker,const vr_bili_p2_recovery_operator *,
    vr_bili_p2_recovery_ticket *,const char *task,const char *publish,const char *json,size_t length,const atomic_bool *,vr_bili_p2_recovery_receipt *,vr_error *);
/* Original independent operator CLI, NOT an HTTP route. Existing upload
 * only, no upload/edit/Worker execution. */
vr_bili_p2_recovery_result vr_bili_p2_resume_uploaded_draft(vr_db_pool *,const char *marker,const vr_bili_p2_recovery_operator *,
    vr_bili_p2_recovery_ticket *,const char *publish,int64_t p1_cid,int64_t p2_cid,const atomic_bool *,vr_bili_p2_recovery_receipt *,vr_error *);
#endif
