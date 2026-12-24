#ifndef VIDEOROLL_SUBTITLE_SRT_CODEC_H
#define VIDEOROLL_SUBTITLE_SRT_CODEC_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant canonical SRT codec, synthetic JSON only: {op:"parse",text}
 * or {op:"write",cues}. Synthetic {op:"tts_snapshot",snapshot} returns
 * primary-only fictional canonical marker SRT and its SHA256. Other success
 * returns owned JSON array or JSON string. No actual captions, media, pins,
 * filesystem, worker, model or platform upload normalization. */
int vr_subtitle_srt_codec(const char *raw,size_t length,char **response,vr_error *error);
#endif
