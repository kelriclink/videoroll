#ifndef VIDEOROLL_SUBTITLE_ASS_LAYOUT_H
#define VIDEOROLL_SUBTITLE_ASS_LAYOUT_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant pure video_ass synthetic layout; JSON op layout or width probe.
 * Success yields owned JSON string or width-hundredths array. No fonts,
 * renderer, media, actual captions, worker, storage or route. */
int vr_subtitle_ass_layout(const char *raw,size_t length,char **response,vr_error *error);
#endif
