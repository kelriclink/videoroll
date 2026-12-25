#ifndef VIDEOROLL_SAU_WORKER_OBSERVED_DRAFT_H
#define VIDEOROLL_SAU_WORKER_OBSERVED_DRAFT_H
#include "videoroll/sau_publish_lifecycle_draft.h"
#include <stdint.h>

/* Private, one-use claim/marker evidence. No raw credential or media path
 * is exported. Capture must be called within the same B106 claim
 * transaction after all three native leases are written, before commit.
 * No current caller. Both compile and fixture namespace/marker gates
 * required; batch work additionally requires the independent B124 fixture
 * gate and exact original observed terminal aggregate proof. */
typedef struct vr_sau_worker_claim_proof vr_sau_worker_claim_proof;
typedef struct {
    const vr_sau_draft_work *work;
    const char *metadata_sha256,*account_name_sha256,*stored_credential_sha256;
    const char *rotated_at; /* nullable, canonicalizable finite timestamp */
} vr_sau_worker_claim_view;
bool vr_sau_worker_claim_capture_draft(vr_db_transaction *,const char *marker,
    const vr_sau_draft_work *,vr_sau_worker_claim_proof **,vr_error *);
void vr_sau_worker_claim_proof_free(vr_sau_worker_claim_proof *);

/* Must be a separately qualified internal descriptor and credential
 * verifier that binds both to these already claimed fingerprints, never
 * raw request data. This callback must not start a process. No provider
 * or media/credential materialization adapter supplied in this draft. */
typedef bool (*vr_sau_worker_preflight)(void *,const vr_sau_worker_claim_view *,
    const atomic_bool *,vr_error *);
bool vr_sau_worker_mark_started_draft(vr_db_pool *,const char *marker,
    vr_sau_worker_claim_proof *,unsigned timeout_seconds,vr_sau_worker_preflight,void *,
    const atomic_bool *,vr_error *);

/* Only real terminal observation by a separately reviewed process owner
 * may populate this internal receipt. No fabricated platform ID/receipt.
 * A successful CLI exit is submitted/unverified, never published. */
typedef enum {
    VR_SAU_OBS_EXIT,VR_SAU_OBS_SIGNAL,VR_SAU_OBS_TIMEOUT,
    VR_SAU_OBS_SPAWN_FAILURE,VR_SAU_OBS_INTERRUPTED
} vr_sau_observed_kind;
typedef struct {
    vr_sau_observed_kind kind;
    int32_t exit_code,signal;
    bool cleanup_confirmed,refreshed_credential_available;
} vr_sau_observed_exit;
/* Observer only retrieves an actual bounded, terminal result of the
 * exact claimed, marked-started execution; never spawns/dispatches.
 * It must prove exact process ownership, wait/reap, and owned group
 * cleanup itself. The service does not accept an exit DTO directly. */
typedef bool (*vr_sau_worker_observer)(void *,const vr_sau_worker_claim_view *,
    const char *started_at,vr_sau_observed_exit *,const atomic_bool *,vr_error *);
bool vr_sau_worker_finish_observed_draft(vr_db_pool *,const char *marker,
    vr_sau_worker_claim_proof *,vr_sau_worker_observer,void *,
    const atomic_bool *,vr_error *);
#endif
