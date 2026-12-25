#ifndef VIDEOROLL_YOUTUBE_RSS_TRANSPORT_H
#define VIDEOROLL_YOUTUBE_RSS_TRANSPORT_H
#include "videoroll/youtube_source_provider_result.h"
/* Dormant direct-only official RSS transport. No arbitrary URLs, credentials,
 * proxy, supplied resolver/transport callback, or activation by a C caller.
 * The private transport owner is deliberately absent. Future owner separately
 * proves direct/no-proxy/default-UA settings and exact source claim authority.
 * Held/unsafe/incomplete operations do not advance B130 phase. */
bool vr_youtube_source_rss_execute_draft(vr_youtube_subscription_due *,
    const atomic_bool *,vr_source_provider_outcome *,vr_error *);
#endif
