#ifndef VR_SUBTITLE_EXTERNAL_TRANSCRIPT_H
#define VR_SUBTITLE_EXTERNAL_TRANSCRIPT_H

#include "subtitle_external_whisper.h"
#include "videoroll/subtitle_asr_overlap.h"

#define VR_SUBTITLE_CHECKPOINT_LIMIT (32U * 1024U * 1024U)

bool vr_subtitle_read_cues(yyjson_val *array,uint64_t clip,vr_asr_overlap_cue **out,size_t *count);
bool vr_external_transcript_fingerprint(const vr_external_whisper *provider,
    const char *video_digest, double duration, char hex[65], vr_error *error);
bool vr_asr_legacy_fingerprint(const vr_external_whisper *provider,const char *digest,
    double duration,char hex[65],vr_error *error);
typedef bool (*vr_asr_timing_request)(void *context,yyjson_doc **vad,vr_error *error);
bool vr_external_transcript_checkpoint(yyjson_val *response, const vr_external_whisper *provider,
    double duration, const char *fingerprint, vr_asr_timing_request timing, void *context,
    char **bytes, size_t *size, vr_error *error);
#include "videoroll/subtitle_asr_semantic.h"
#include "videoroll/subtitle_asr_timing.h"
typedef struct {
    vr_asr_overlap_cue *cues;
    vr_semantic_word *words;
    vr_asr_timing_span *spans;
    size_t count,word_count,span_count;
    bool fallback,missing_language,mixed_languages;
    char *language;
} vr_asr_timeline;
void vr_asr_timeline_clear(vr_asr_timeline *timeline);
bool vr_asr_timeline_append(vr_asr_timeline *timeline,yyjson_val *checkpoint,const vr_external_whisper *provider,
    double seconds,const char *fingerprint,vr_error *error);
bool vr_asr_timeline_finish(vr_asr_timeline *timeline,const vr_external_whisper *provider,
    vr_asr_overlap_cue **cues,size_t *count,char **language,vr_error *error);
yyjson_mut_val *vr_subtitle_cues_json(yyjson_mut_doc *doc, const vr_asr_overlap_cue *cues,
    size_t count, bool legacy);
bool vr_subtitle_hash(const void *bytes, size_t length, char hex[65]);

#endif
