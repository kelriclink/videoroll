#ifndef VR_LOCAL_RENDER_H
#define VR_LOCAL_RENDER_H

#include "render_input.h"

bool vr_local_render_retry(bool *hw_decode,uint64_t *adaptive,uint64_t original);

typedef struct {
    int64_t frame;
    double fps,speed,seconds,duration;
    const char *operation;
} vr_local_render_progress;

typedef void (*vr_local_render_report)(void *context,const vr_local_render_progress *progress);

typedef struct {
    vr_storage_new_stream *stream,*subtitle;
    vr_render_asset existing,existing_subtitle;
    char key[160],subtitle_key[128],digest[65],metrics[1536];
    uint64_t size;
    bool reused;
} vr_local_render_output;

bool vr_local_render_run(const vr_config *config,const vr_native_stage_lease *lease,vr_render_input *input,
    vr_storage_digest_guard guard,vr_local_render_report report,void *context,
    vr_local_render_output *output,vr_error *error);
void vr_local_render_free(vr_local_render_output *output);
bool vr_extract_asr_window(const vr_config *config,int input,int output,double start,double seconds,
    bool flac,vr_storage_digest_guard guard,void *context,vr_error *error);
bool vr_extract_subtitle_wav(const vr_config *config,int input,int output,
    vr_storage_digest_guard guard,void *context,vr_error *error);

#endif
