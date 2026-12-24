#ifndef VIDEOROLL_SUBTITLE_SRT_CODEC_H
#define VIDEOROLL_SUBTITLE_SRT_CODEC_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant canonical SRT codec, synthetic JSON only: {op:"parse",text}
 * or {op:"write",cues}. Success returns owned JSON array or JSON string.
 * No actual media, filesystem, worker, or platform upload normalization. */
int vr_subtitle_srt_codec(const char *raw,size_t length,char **response,vr_error *error);
#endif
