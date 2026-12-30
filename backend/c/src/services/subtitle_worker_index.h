#ifndef VR_SUBTITLE_WORKER_INDEX_H
#define VR_SUBTITLE_WORKER_INDEX_H
#include "subtitle_worker_translate.h"

typedef struct {
    vr_model_provider provider;
    size_t batch_size,context_chars;
    char *domain,*glossary,*instruction,*source_text;
    size_t *offsets,source_bytes,source_chars;
    yyjson_doc *identity;
} vr_subtitle_index;

bool vr_subtitle_index_prepare(vr_subtitle_index *index,yyjson_val *settings,
    const vr_asr_overlap_cue *source,size_t count,vr_error *error);
void vr_subtitle_index_clear(vr_subtitle_index *index);
bool vr_subtitle_index_batch(vr_subtitle_execution *s,const vr_subtitle_index *index,
    const vr_asr_overlap_cue *source,size_t count,size_t start,size_t end,const char *style,
    yyjson_val *context,vr_translation_rows *out,vr_error *error);
#endif
