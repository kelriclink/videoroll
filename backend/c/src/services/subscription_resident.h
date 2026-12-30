#ifndef VR_SUBSCRIPTION_RESIDENT_H
#define VR_SUBSCRIPTION_RESIDENT_H

#include "videoroll/youtube_source_provider_result.h"

/* Private synthetic consumer. Both pools must be dedicated, refer to the
 * same isolated PostgreSQL database, and be distinct. Each round uses one
 * lock connection at a time. Each consumer owns its pools and fixtures. */
typedef bool (*vr_subscription_resident_deliver)(void *opaque, const char *source_uuid,
    vr_youtube_subscription_phase phase, const atomic_bool *cancel,
    vr_source_provider_delivery *delivery, vr_error *error);
/* Deliver must honor cancellation and return within 10 seconds. Bodies are
 * borrowed until the next call or round return. Return true with a failed
 * delivery for a known provider failure; false aborts without settlement.
 * No production provider is supported or selected; UUIDs below are explicit. */
typedef struct {
    vr_youtube_subscription_gate gate;
    const char *const *source_uuids;
    size_t source_count;                     /* 1..256 */
    unsigned tick_seconds;                  /* 1..3600 */
    unsigned failure_cooldown_seconds;      /* 1..86400, max with normal due interval */
    vr_subscription_resident_deliver deliver;
    void *opaque;
    /* Optional private CONNECT fixture, only in a separately compiled test.
     * Both fields are required together. Reload settings before every RSS
     * attempt; deliver still supplies synthetic flat events. */
    const vr_config *rss_fixture_config;
    unsigned rss_fixture_proxy_port;
} vr_subscription_resident_options;

typedef struct {
    size_t eligible, busy, cooling, skipped, succeeded, failed;
    bool paused;
} vr_subscription_resident_summary;

bool vr_subscription_resident_round(vr_db_pool *db, vr_db_pool *lock_db,
    const vr_subscription_resident_options *, const atomic_bool *cancel,
    vr_subscription_resident_summary *, vr_error *);
/* Run immediately, then wait tick_seconds after each completed round.
 * Ordinary known feed failures do not stop the loop; held/uncertain
 * outcomes stop it. Cancellation is graceful between rounds. */
bool vr_subscription_resident_run(vr_db_pool *db, vr_db_pool *lock_db,
    const vr_subscription_resident_options *, const atomic_bool *cancel, vr_error *);
#endif
