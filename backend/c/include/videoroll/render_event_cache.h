#ifndef VIDEOROLL_RENDER_EVENT_CACHE_H
#define VIDEOROLL_RENDER_EVENT_CACHE_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant synthetic ASS static detection / event-cache plan. JSON op
 * static, plan, rate, timestamp or band (synthetic resized script and height).
 * Synthetic render_info/adaptive_av1/adaptive_nvenc consume fictional JSON metadata.
 * estimated_cost/render_score return synthetic cost/aging arithmetic only.
 * No actual ASS files/renderer/FFmpeg,
 * GPU/media/worker/storage or routes. Success yields owned JSON. */
int vr_render_event_cache(const char *raw,size_t length,char **response,vr_error *error);
#endif
