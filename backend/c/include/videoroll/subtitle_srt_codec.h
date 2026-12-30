#ifndef VIDEOROLL_SUBTITLE_SRT_CODEC_H
#define VIDEOROLL_SUBTITLE_SRT_CODEC_H
#include <stddef.h>
#include <stdbool.h>
#include <yyjson.h>
#include "videoroll/error.h"
/* Dormant canonical SRT codec, synthetic JSON only: {op:"parse",text}
 * or {op:"write",cues}. Synthetic {op:"tts_snapshot",snapshot} returns
 * primary-only fictional canonical marker SRT and its SHA256. Other success
 * returns owned JSON array or JSON string. No actual captions, media, pins,
 * filesystem, worker, model or platform upload normalization. */
int vr_subtitle_srt_codec(const char *raw,size_t length,char **response,vr_error *error);
/* Parse real SRT bytes into a length-delimited array of cues. */
bool vr_subtitle_parse_srt(const char *raw,size_t length,char **cues,size_t *cue_bytes,vr_error *error);
/* Serializes a typed SubtitleCue array into owned SRT bytes. */
bool vr_subtitle_write_srt(yyjson_val *rows,char **srt,size_t *length,vr_error *error);
#endif
