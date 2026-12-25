#ifndef VIDEOROLL_YOUTUBE_SUBSCRIPTION_TICK_H
#define VIDEOROLL_YOUTUBE_SUBSCRIPTION_TICK_H
#include "videoroll/youtube_source_provider_result.h"
/* Dormant tick owner: synthetic fixture only, no timer, CLI or Worker
 * registration. Caller serializes owner and preserves DB pool lifetime. */
typedef struct vr_youtube_subscription_tick vr_youtube_subscription_tick;
typedef enum {
    VR_SUB_TICK_HELD=0,VR_SUB_TICK_NEEDS_SOURCE,VR_SUB_TICK_NEEDS_FEED,
    VR_SUB_TICK_SOURCE_READY,VR_SUB_TICK_COMPLETE,VR_SUB_TICK_ERROR
} vr_youtube_subscription_tick_state;
typedef struct {
    bool independently_reviewed_owned_tick;
    vr_youtube_subscription_gate source_gate;
} vr_youtube_subscription_tick_gate;
typedef struct {
    size_t ordinal; /* original ordered due snapshot position */
    char source_uuid[37];
    vr_youtube_subscription_intent source;
    uint64_t heartbeat_interval_seconds;
} vr_youtube_subscription_tick_intent;
typedef struct {
    size_t snapshot_count,visited,skipped,settled_failures;
    uint64_t source_scans_completed; /* exact Rust scan_due Ok(report) count */
    uint64_t next_tick_seconds;      /* parsed default30, min15; no actual sleep */
    bool paused; /* pause observed at per-ID controller check only */
} vr_youtube_subscription_tick_summary;
bool vr_youtube_subscription_tick_begin(vr_db_pool *,const vr_youtube_subscription_tick_gate *,
    bool source_scanner_enabled,int64_t configured_ttl,uint64_t configured_tick_seconds,
    const atomic_bool *,vr_youtube_subscription_tick **,vr_error *);
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_get_state(const vr_youtube_subscription_tick *);
bool vr_youtube_subscription_tick_summary_read(const vr_youtube_subscription_tick *,vr_youtube_subscription_tick_summary *);
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_claim_next(vr_youtube_subscription_tick *,const atomic_bool *,vr_error *);
bool vr_youtube_subscription_tick_view(const vr_youtube_subscription_tick *,vr_youtube_subscription_tick_intent *);
/* Must be driven at the original heartbeat interval while external synthetic
 * deliveries are pending. Accept/finish recheck and renew if due. */
bool vr_youtube_subscription_tick_heartbeat(vr_youtube_subscription_tick *,const atomic_bool *,vr_error *);
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_accept(vr_youtube_subscription_tick *,
    size_t ordinal,const char *source_uuid,vr_youtube_subscription_phase,const vr_source_provider_delivery *,
    const atomic_bool *,vr_source_provider_outcome *,vr_error *);
/* Native launch wholly held: B148 no process, B153 RSS owner separately
 * absent. No actual provider invocation unless separately qualified later. */
bool vr_youtube_subscription_tick_native_step(vr_youtube_subscription_tick *,const atomic_bool *,vr_error *);
/* Once per terminal source: exact report on SUCCEEDED, no report on
 * FAILED known all-feed failure history settled; HELD means stop the
 * outer tick, including any uncertain item effects after feed complete. */
vr_youtube_subscription_finish_outcome vr_youtube_subscription_tick_finish(vr_youtube_subscription_tick *,
    const atomic_bool *,char **report,size_t *,vr_error *);
/* Free memory only, never blindly release or retry uncertain DB claim. */
void vr_youtube_subscription_tick_free(vr_youtube_subscription_tick *);
#endif
