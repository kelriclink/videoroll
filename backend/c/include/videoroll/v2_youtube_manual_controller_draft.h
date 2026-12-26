#ifndef VR_V2_YOUTUBE_MANUAL_CONTROLLER_DRAFT_H
#define VR_V2_YOUTUBE_MANUAL_CONTROLLER_DRAFT_H
#include "videoroll/v2_youtube_manual_scan_draft.h"
#include "videoroll/youtube_source_provider_result.h"
#include "videoroll/youtube_source_process.h"
typedef struct vr_v2_manual_controller vr_v2_manual_controller;
typedef struct vr_v2_manual_controller_owner vr_v2_manual_controller_owner;
typedef struct vr_v2_manual_delivery_receipt vr_v2_manual_delivery_receipt;
typedef enum {VR_V2_MANUAL_HELD=0,VR_V2_MANUAL_NEEDS_FEED,VR_V2_MANUAL_READY,VR_V2_MANUAL_COMPLETE,VR_V2_MANUAL_FAILED} vr_v2_manual_state;
typedef struct {
    char source_uuid[37];uint64_t sequence,heartbeat_interval_seconds;
    vr_youtube_subscription_intent source;
} vr_v2_manual_intent;
/* This is an internal owner, not an HTTP response. B240 claim outcome
 * retained separately even if the controller never reaches a feed phase. */
int vr_v2_manual_controller_begin(vr_db_pool *,const vr_v2_manual_controller_owner *,
    const vr_v2_manual_scan_owner *,const char *decoded_id,const atomic_bool *,
    vr_v2_manual_scan_outcome *,vr_v2_manual_controller **,vr_error *);
bool vr_v2_manual_controller_view(const vr_v2_manual_controller *,vr_v2_manual_intent *);
bool vr_v2_manual_controller_heartbeat(vr_v2_manual_controller *,const atomic_bool *,vr_error *);
/* Only independently retained one-use receipt; no raw flags/body constructor. */
vr_v2_manual_state vr_v2_manual_controller_accept(vr_v2_manual_controller *,
    const vr_v2_manual_delivery_receipt *,const atomic_bool *,vr_source_provider_outcome *,vr_error *);
/* Only accepts a previously completed exact B148 owned process. No launch. */
vr_v2_manual_state vr_v2_manual_controller_accept_process(vr_v2_manual_controller *,
    vr_youtube_source_process **,const atomic_bool *,vr_source_provider_outcome *,vr_error *);
vr_youtube_subscription_finish_outcome vr_v2_manual_controller_finish(vr_v2_manual_controller *,
    const atomic_bool *,char **report,size_t *,vr_error *);
vr_v2_manual_state vr_v2_manual_controller_state(const vr_v2_manual_controller *);
/* Release only completed or known-failed local owners; held owners retained. */
bool vr_v2_manual_controller_release(vr_v2_manual_controller **);
#endif
