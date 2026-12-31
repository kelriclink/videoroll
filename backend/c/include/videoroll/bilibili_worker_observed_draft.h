#ifndef VIDEOROLL_BILIBILI_WORKER_OBSERVED_DRAFT_H
#define VIDEOROLL_BILIBILI_WORKER_OBSERVED_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>

/* Exact scheduler-owned publish WorkItem identity, no raw request DTO.
 * New controller scopes original direct nonbatch only, no parallel/P2
 * append or automatic registration. All entry points hard-off absent
 * independently qualified fixture compile gate. No actual transport. */
typedef struct {const char *task,*workflow,*job,*lease_token;int32_t generation;} vr_bili_worker_item;
typedef struct vr_bili_worker_proof vr_bili_worker_proof;
typedef struct {
    const char *task,*workflow,*stage_job,*original_publish_job,*account,*selected_cookie_fingerprint;
    const char *configuration_sha256,*original_metadata_sha256;
    unsigned parts;bool optional_subtitle_admitted;
} vr_bili_worker_view;
bool vr_bili_worker_capture_draft(vr_db_pool *,const char *marker,const vr_bili_worker_item *,
    const atomic_bool *,vr_bili_worker_proof **,vr_error *);
void vr_bili_worker_proof_free(vr_bili_worker_proof *);
/* Trusted actual selected-account/review/media/creator validation and upload
 * admission verifier, no browser/upload/submit. Not supplied in this draft. */
typedef bool (*vr_bili_worker_preflight)(void *,const vr_bili_worker_view *,char binding_sha256[65],const atomic_bool *,vr_error *);
bool vr_bili_worker_mark_started_draft(vr_db_pool *,const char *marker,vr_bili_worker_proof *,
    vr_bili_worker_preflight,void *,const atomic_bool *,vr_error *);
bool vr_bili_worker_progress_draft(vr_db_pool *,const char *marker,vr_bili_worker_proof *,
    uint64_t done_before,uint64_t done,uint64_t total,bool active,const atomic_bool *,vr_error *);
/* Actual observer only returns bounded, original confirmed structured
 * receipt from the exact already-started submission, or a sanitized
 * uncertain terminal error. Never invokes upload/create/append/retry.
 * Receipt buffer is malloc-owned. No raw HTTP/worker output or credential. */
typedef enum {VR_BILI_OBS_CONFIRMED,VR_BILI_OBS_UNCERTAIN,VR_BILI_OBS_REJECTED} vr_bili_worker_outcome;
typedef struct {vr_bili_worker_outcome outcome;char *receipt_json;size_t receipt_length;const char *safe_error;} vr_bili_worker_observation;
typedef bool (*vr_bili_worker_observer)(void *,const vr_bili_worker_view *,const char *started_at,
    vr_bili_worker_observation *,const atomic_bool *,vr_error *);
bool vr_bili_worker_finish_draft(vr_db_pool *,const char *marker,vr_bili_worker_proof *,
    vr_bili_worker_observer,void *,const atomic_bool *,vr_error *);
bool vr_bili_worker_fail_before_start(vr_db_pool *,const char *lease,vr_bili_worker_proof *,const atomic_bool *,vr_error *);
/* Internal scheduler repeat-error transaction hook; independently gated. */
bool vr_worker_record_bili_publish_failure_draft(vr_db_transaction *,const char *task,const char *workflow,
    const char *job,const char *lease,const char *generation,const char *marker,const char *message,bool *triggered,vr_error *);
#endif
