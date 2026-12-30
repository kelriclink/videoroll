#ifndef VR_SUBTITLE_TRANSLATION_PLAN_H
#define VR_SUBTITLE_TRANSLATION_PLAN_H
#include "subtitle_external_transcript.h"

typedef struct {size_t start,end;} vr_subtitle_span;
typedef struct {
    double soft,hard;
    vr_subtitle_span *scenes,*batches;
    size_t scene_count,batch_count;
} vr_subtitle_scene_plan;

bool vr_subtitle_scene_plan_build(const vr_asr_overlap_cue *rows,size_t count,size_t width,
    bool pack,vr_subtitle_scene_plan *plan,vr_error *error);
void vr_subtitle_scene_plan_clear(vr_subtitle_scene_plan *plan);
yyjson_mut_val *vr_subtitle_scene_context(yyjson_mut_doc *doc,const vr_subtitle_scene_plan *plan,
    const vr_asr_overlap_cue *source,const vr_asr_overlap_cue *translated,size_t count,size_t batch,size_t scene);
yyjson_mut_val *vr_subtitle_scene_json(yyjson_mut_doc *doc,const vr_subtitle_scene_plan *plan,
    yyjson_val *settings,unsigned parallelism);

#endif
