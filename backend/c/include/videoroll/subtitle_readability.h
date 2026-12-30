#ifndef VIDEOROLL_SUBTITLE_READABILITY_H
#define VIDEOROLL_SUBTITLE_READABILITY_H
#include <stddef.h>
#include <yyjson.h>
#include "videoroll/error.h"
/* Dormant synthetic adaptive profile/display-only optimize, op profile,
 * optimize or width. Success owned JSON. No arbitrary profile, report,
 * actual media, translation/checkpoint, worker, storage or route. */
int vr_subtitle_readability(const char *raw,size_t length,char **response,vr_error *error);
/* Optimize the translated timeline for display and report on all three timelines.
 * The returned document owns display cues, stats and the quality report. */
bool vr_subtitle_readability_display(yyjson_val *source,yyjson_val *translated,yyjson_val *memory,
                                    const char *lang,bool bilingual,
                                    yyjson_doc **out,vr_error *error);
#endif
