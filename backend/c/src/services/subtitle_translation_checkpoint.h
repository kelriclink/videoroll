#ifndef VR_SUBTITLE_TRANSLATION_WORKER_CHECKPOINT_H
#define VR_SUBTITLE_TRANSLATION_WORKER_CHECKPOINT_H
#include "subtitle_external_ledger.h"

bool vr_subtitle_translate_rows(vr_subtitle_execution *s,const vr_asr_overlap_cue *source,
    size_t count,vr_asr_overlap_cue **translated,yyjson_doc **metadata,vr_error *error);

#endif
