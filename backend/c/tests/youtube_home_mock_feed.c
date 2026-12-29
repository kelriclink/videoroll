#include "videoroll/youtube_home_feed.h"

#include <string.h>

/* This symbol is wrapped only in the noninstalled offline executable. */
bool __wrap_vr_youtube_home_feed_fetch(const char *cookies, const char *proxy,
                                      size_t limit, bool long_only, uint64_t minimum,
                                      vr_youtube_home_feed *feed, vr_error *error) {
    (void)proxy;
    if (!cookies || !strstr(cookies, "offline-cookie") ||
        limit != 2U || !long_only || minimum != 123U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unexpected fixture scan settings");
        return false;
    }
    *feed = (vr_youtube_home_feed){0};
    feed->stats.candidate_count = 3U;
    feed->stats.min_duration_seconds = minimum;
    vr_error_clear(error);
    return true;
}
