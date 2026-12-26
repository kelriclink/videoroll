#ifndef VIDEOROLL_SUBTITLE_ASR_OVERLAP_H
#define VIDEOROLL_SUBTITLE_ASR_OVERLAP_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#define VR_ASR_OVERLAP_MAX_CUES 10000U
typedef struct {
    uint64_t start_ms,end_ms;
    char *text,*secondary_text;
    bool has_confidence;double confidence;
} vr_asr_overlap_cue;
/* Reuse the existing qualified overlap algorithm on actual typed cues.
 * Input is borrowed; all output strings/rows owned; no partial result. */
bool vr_asr_overlap_reconcile_typed(const vr_asr_overlap_cue *rows,size_t count,
    vr_asr_overlap_cue **result,size_t *result_count);
void vr_asr_overlap_typed_free(vr_asr_overlap_cue *rows,size_t count);
#include "videoroll/error.h"
/* Dormant synthetic chunk ASR overlap reconciliation; op reconcile,
 * token_probe or tokens. Success returns owned JSON. No audio/model,
 * media, checkpoint, worker, filesystem or route. */
int vr_subtitle_asr_overlap(const char *raw,size_t length,char **response,vr_error *error);
#endif
