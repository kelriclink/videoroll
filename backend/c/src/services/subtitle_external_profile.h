#ifndef VR_SUBTITLE_EXTERNAL_PROFILE_H
#define VR_SUBTITLE_EXTERNAL_PROFILE_H

#include "render_input.h"
#include "subtitle_external_whisper.h"

typedef struct {
    const char *task,*workflow;
    const vr_config *config;
    vr_db_result *rows;
    vr_render_asset raw;
    const char *raw_id,*raw_size,*target;
    vr_external_whisper provider;
    yyjson_doc *profile,*settings,*options,*translation_settings;
    char *endpoint,*secret,*request;
    size_t secret_length;
    uint32_t scales[2];
    bool bilingual,export_ass,translate,youtube;
    const char *youtube_mode,*source_url;
    yyjson_doc *selection;
    yyjson_doc *local;
    char *model_path,*local_identity,*pinned_model;
    bool captions_only;
} vr_external_subtitle_profile;

bool vr_subtitle_resolve_asr(vr_external_subtitle_profile *p,const char *settings,vr_error *e);
bool vr_external_subtitle_admit(vr_db_transaction *tx,void *context,bool *eligible,vr_error *error);
void vr_external_subtitle_profile_free(vr_external_subtitle_profile *profile);

#endif
