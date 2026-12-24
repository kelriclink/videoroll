#ifndef VIDEOROLL_SUBTITLE_READABILITY_H
#define VIDEOROLL_SUBTITLE_READABILITY_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant synthetic adaptive profile/display-only optimize, op profile,
 * optimize or width. Success owned JSON. No arbitrary profile, report,
 * actual media, translation/checkpoint, worker, storage or route. */
int vr_subtitle_readability(const char *raw,size_t length,char **response,vr_error *error);
#endif
