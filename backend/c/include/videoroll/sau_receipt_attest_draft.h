#ifndef VIDEOROLL_SAU_RECEIPT_ATTEST_DRAFT_H
#define VIDEOROLL_SAU_RECEIPT_ATTEST_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Administrative operator attestation, NOT automated platform verification.
 * No HTTP ingress, credential/provider or Worker caller. */
typedef struct vr_sau_attest_ticket vr_sau_attest_ticket;
typedef struct {
    bool (*current_actor)(void *,vr_db_pool *,const char *marker,vr_error *);
    void *context;
} vr_sau_attest_operator;
typedef enum {VR_SAU_ATTEST_HELD,VR_SAU_ATTEST_INVALID,VR_SAU_ATTEST_NOT_FOUND,VR_SAU_ATTEST_CONFLICT,
    VR_SAU_ATTEST_OK,VR_SAU_ATTEST_UNKNOWN_RETAINED} vr_sau_attest_result;
typedef struct {char task[37],job[37],batch[37],request_sha256[65];bool committed,replayed;char *body;} vr_sau_attest_receipt;
/* Opaque ticket has no issuer or constructor, exact one-use typed operation
 * authority bound DB/marker/task/job/body digest, never remint unknown. */
vr_sau_attest_result vr_sau_receipt_attest_draft(vr_db_pool *,const char *,const vr_sau_attest_operator *,vr_sau_attest_ticket *,
    const char *task,const char *job,const char *json,size_t length,const atomic_bool *,vr_sau_attest_receipt *,vr_error *);
#endif
