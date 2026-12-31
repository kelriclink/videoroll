#ifndef VR_BILI_SUBTITLE_CONTINUATION_DRAFT_H
#define VR_BILI_SUBTITLE_CONTINUATION_DRAFT_H
#include "videoroll/db.h"
#include "videoroll/config.h"
#include <stdatomic.h>
#include <stdint.h>
/* Caller holds original Task→workflow→stage→publish→inbox locks and confirmed publication write inside existing tx,
 * before task/Worker success and cleanup. No caller supplied receipt.
 * Independent private gate; no current caller. */
typedef struct {const char *task,*workflow,*stage_job,*lease_token,*original_publish_job;int32_t generation;} vr_bili_subtitle_enqueue_item;
typedef enum {VR_BILI_SUBTITLE_HELD,VR_BILI_SUBTITLE_SKIPPED,VR_BILI_SUBTITLE_ENQUEUED,VR_BILI_SUBTITLE_DEFERRED} vr_bili_subtitle_enqueue_result;
/* Readiness only, no DB or side effects; exact independent private
 * authority, never infer from marker or operation state. */
bool vr_bili_subtitle_enqueue_ready_draft(const char *marker);
vr_bili_subtitle_enqueue_result vr_bili_subtitle_enqueue_optional_draft(vr_db_transaction *,const char *marker,
    const vr_bili_subtitle_enqueue_item *,const atomic_bool *,vr_error *);
/* Exact already claimed native sync row, verified publication/asset and
 * timeline fingerprints. Never accepts raw HTTP request or credentials. */
typedef struct {
    const char *task,*workflow,*publish_stage,*original_publish_job,*source_key,*source_sha256,*timeline_key,*timeline_sha256;
    const char *bvid,*account,*binding_sha256;
    int64_t aid;unsigned expected_parts;
} vr_bili_subtitle_claim_view;
typedef struct {unsigned part;int64_t cid;char language[3],track_sha256[65];bool absent;} vr_bili_subtitle_track;
typedef struct {
    /* Independent exclusive actor ownership of exact durable claim;
     * check before each preparatory upload, marker and presave. */
    bool (*exclusive_owner)(void *,const vr_bili_subtitle_claim_view *,const char *lease_token,const atomic_bool *,vr_error *);
    /* Independently verify actual current selected credential binding,
     * exact owner/public archive CID mapping and owned source/timeline
     * bytes/track generation; no preparatory upload in this callback. */
    bool (*verify_track)(void *,const vr_bili_subtitle_claim_view *,vr_bili_subtitle_track *,
        const atomic_bool *,vr_error *);
    /* Actual exact preparatory SRT upload (no draft preSave), returns
     * typed credential-free location from same track. No implementation supplied. */
    bool (*upload_track)(void *,const vr_bili_subtitle_claim_view *,const vr_bili_subtitle_track *,
        char location[4096],const atomic_bool *,vr_error *);
    /* Exactly one actual draft preSave attempt, after durable marker.
     * True only actual code0; false/ambiguous never replay. */
    bool (*pre_save)(void *,const vr_bili_subtitle_claim_view *,const vr_bili_subtitle_track *,const char *location,
        const atomic_bool *,vr_error *);
    void *context;
} vr_bili_subtitle_track_operator;
typedef enum {VR_BILI_TRACK_HELD,VR_BILI_TRACK_ALREADY,VR_BILI_TRACK_RETRY_BEFORE_MARKER,
    VR_BILI_TRACK_ACKED,VR_BILI_TRACK_UNKNOWN_SETTLED,VR_BILI_TRACK_UNKNOWN_RETAINED} vr_bili_subtitle_track_result;
/* One already-claimed track transition; not global claim/dispatch/final
 * submitted proof. All tracks and source refs remain held for original
 * completion reconciliation. No real adapter/caller. */
vr_bili_subtitle_track_result vr_bili_subtitle_run_track_draft(vr_db_pool *,const vr_config *,const char *marker,
    const char *publish_stage,const char *lease_token,const vr_bili_subtitle_track_operator *,
    const atomic_bool *,vr_error *);
#endif
