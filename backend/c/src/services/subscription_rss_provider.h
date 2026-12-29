#ifndef VR_SUBSCRIPTION_RSS_PROVIDER_H
#define VR_SUBSCRIPTION_RSS_PROVIDER_H

#include "videoroll/youtube_source_provider_result.h"

/* Private RSS-only adapter. A trusted owner separately authorizes exactly
 * one local HTTP CONNECT listener. Neither requests nor DB settings grant
 * that authority. No direct, ambient or credentialed route.
 * No settings/DB read is performed during transfer. */
typedef struct vr_subscription_rss_provider vr_subscription_rss_provider;

/* One runtime-settings snapshot, using the downloader selection rules.
 * Requires a NULL-initialized output pointer, disabled cookies and stock
 * provider. Pass a caller-owned DB and already loaded configuration, never
 * discover either. The settings read precedes the transfer deadline. */
bool vr_subscription_rss_provider_init(vr_subscription_rss_provider **,
    const vr_config *, vr_db_pool *, unsigned authorized_proxy_port, vr_error *);
/* The caller keeps the provider alive until all reads have completed. */
void vr_subscription_rss_provider_free(vr_subscription_rss_provider *);

/* Accept only the exact, derived RSS phase of a subscription intent. Flat
 * phases hold (no child process and no fabricated failure). Transfer must
 * complete and parsing must return before the same monotonic 8 s deadline
 * to publish a result; successful body at most 2 MiB. Pass an empty out.
 * On failure/hold, out remains empty. Parser feed ownership transfers only
 * on OK. No settlement, source/lease acquisition, or resident activation.
 * The owner must recheck lease/phase before consuming OK or recording FAILED;
 * HELD/INTERNAL are not settlement events. */
vr_source_provider_outcome vr_subscription_rss_provider_read(const vr_subscription_rss_provider *,
    const vr_youtube_subscription_intent *, const atomic_bool *, vr_source_provider_feed *, vr_error *);

#endif
