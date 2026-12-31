#ifndef VR_SUBTITLE_EXTERNAL_OUTPUT_H
#define VR_SUBTITLE_EXTERNAL_OUTPUT_H

#include "subtitle_external_profile.h"
#include "subtitle_external_transcript.h"
#include "videoroll/download_reuse.h"

typedef struct {
    char key[144],digest[65];
    const char *kind;
    char *data;
    size_t length;
} vr_subtitle_file;

typedef struct {
    vr_subtitle_file legacy,final,metadata,srt,ass;
    const char *language;
    char *receipt;
    size_t count;
} vr_subtitle_output;

bool vr_subtitle_output_prepare(const vr_external_subtitle_profile *p,const vr_native_subtitle_lease *lease,
    const vr_video_probe *probe,const vr_asr_overlap_cue *rows,const vr_asr_overlap_cue *translated,size_t count,const char *language,
    yyjson_val *translation,vr_subtitle_output *out,vr_error *error);
void vr_subtitle_output_free(vr_subtitle_output *out);

#endif
