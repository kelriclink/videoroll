#ifndef VIDEOROLL_YOUTUBE_SOURCE_PROVIDER_RESULT_H
#define VIDEOROLL_YOUTUBE_SOURCE_PROVIDER_RESULT_H
#include "videoroll/youtube_sources.h"

/* Pure response decoding. Supplied synthetic body/output only: no actual
 * process, network, credentials, file or DB. B130 typed feed item dependency. */
typedef enum {VR_SOURCE_PROVIDER_FLAT=0,VR_SOURCE_PROVIDER_RSS} vr_source_provider_kind;
typedef struct {
    vr_source_provider_kind kind;
    bool transfer_completed; /* completed process/HTTP body */
    int process_exit_code;   /* FLAT; zero required */
    unsigned http_status;    /* RSS; 2xx required */
    const unsigned char *body;
    size_t body_length;
} vr_source_provider_delivery;
typedef struct {
    bool present;
    int64_t epoch;
    uint32_t nanoseconds;
} vr_source_provider_cutoff; /* optional flat parser cutoff, due bridge none */
typedef struct {
    vr_youtube_subscription_item *items;
    size_t count;
} vr_source_provider_feed;
typedef enum {
    VR_SOURCE_PROVIDER_OK=0,VR_SOURCE_PROVIDER_FAILED,VR_SOURCE_PROVIDER_HELD,VR_SOURCE_PROVIDER_INTERNAL
} vr_source_provider_outcome;
vr_source_provider_outcome vr_source_provider_decode(const vr_source_provider_delivery *,
    const vr_source_provider_cutoff *,const atomic_bool *,vr_source_provider_feed *,const char **detail);
void vr_source_provider_feed_clear(vr_source_provider_feed *);
/* Synthetic continuation bridge only, hard-off with B130 macro absent.
 * A qualified original failure advances the B130 failure/fallback event.
 * Held/internal parsing leaves the phase untouched; must not fake empty
 * successful or ordinary failed feed. Caller must abort or resolve hold. */
bool vr_youtube_subscription_provider_event(vr_youtube_subscription_due *,vr_youtube_subscription_phase,
    const vr_source_provider_delivery *,const atomic_bool *,vr_source_provider_outcome *,vr_error *);
#endif
