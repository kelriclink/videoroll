#ifndef VIDEOROLL_SUBTITLE_ASR_TIMING_H
#define VIDEOROLL_SUBTITLE_ASR_TIMING_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "videoroll/error.h"
typedef struct {uint64_t start_ms,end_ms;} vr_asr_timing_span;
/* Pure native timing. False means temporary allocation failure or input
 * outside bounded native support. Original rollback is normal true. */
bool vr_asr_timing_refine(vr_asr_timing_span *cues,size_t count,
                         const vr_asr_timing_span *spans,size_t span_count,uint64_t end_limit);
/* Dormant synthetic JSON boundary; parse or refine only, no VAD/provider,
 * media, task/worker/checkpoint or route. 200 returns owned JSON. */
int vr_subtitle_asr_timing(const char *raw,size_t length,char **response,vr_error *error);
#endif
