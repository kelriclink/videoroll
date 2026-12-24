#ifndef VIDEOROLL_YOUTUBE_HOME_HISTORY_FIXTURE_H
#define VIDEOROLL_YOUTUBE_HOME_HISTORY_FIXTURE_H
#include <stddef.h>

/* Dormant standalone synthetic display DTOs, no actual Home scan/intake,
 * credentials, media, URLs, scheduler, settings mutation, lease or DB. */
typedef struct { const char *data; size_t length; } vr_youtube_home_history_text;
/* Synthetic response marker Value; null represents no response. Failure
 * NULL is None, distinct from an explicit empty failure marker. Output
 * contains only the 11 history counts, log/sample markers and optional error.
 * No timestamp, old settings or owner state. Caller frees JSON. */
int vr_youtube_home_history_project(vr_youtube_home_history_text response,
    vr_youtube_home_history_text failure, char **json, const char **detail);
/* Original three bounded execute options only; not permission to scan. */
int vr_youtube_home_options_project(vr_youtube_home_history_text options,
    char **json, const char **detail);
#endif
