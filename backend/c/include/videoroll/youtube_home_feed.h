#ifndef VIDEOROLL_YOUTUBE_HOME_FEED_H
#define VIDEOROLL_YOUTUBE_HOME_FEED_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char id[12];
    uint64_t duration_seconds;
    bool has_duration;
    bool is_short;
    char *title;
    char *renderer;
} vr_youtube_home_video;

typedef struct {
    size_t candidate_count;
    size_t explicit_shorts_count;
    size_t known_duration_count;
    size_t unknown_duration_count;
    size_t below_min_duration_count;
    size_t kept_unknown_duration_count;
    size_t eligible_count;
    uint64_t min_duration_seconds;
    char **log_lines;
    size_t log_line_count;
} vr_youtube_home_stats;

typedef struct {
    vr_youtube_home_video *videos;
    size_t video_count;
    vr_youtube_home_stats stats;
} vr_youtube_home_feed;

bool vr_youtube_home_feed_fetch(const char *cookies_text, const char *proxy,
                                size_t limit, bool long_videos_only,
                                uint64_t min_duration_seconds,
                                vr_youtube_home_feed *feed, vr_error *error);
void vr_youtube_home_feed_clear(vr_youtube_home_feed *feed);

#endif
