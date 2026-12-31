#ifndef VR_SUBTITLE_WORKER_TRANSLATE_H
#define VR_SUBTITLE_WORKER_TRANSLATE_H
#include "subtitle_external_ledger.h"
#include "videoroll/translation_prompt.h"

bool vr_subtitle_translation_model(vr_subtitle_execution *s,const char *provider_id,
    const char *model_id,vr_model_provider *model,vr_error *e);
bool vr_subtitle_translation_options(const vr_model_provider *model,yyjson_mut_doc *d,
    yyjson_mut_val *body,vr_error *e);
bool vr_subtitle_translation_chat(vr_subtitle_execution *s,const vr_model_provider *model,
    const char *operation,yyjson_mut_doc *payload,vr_model_result *result,vr_error *e);
yyjson_val *vr_subtitle_translation_content(yyjson_doc *reply);
bool vr_subtitle_translation_merge(yyjson_val *prior,yyjson_val *update,const vr_translation_rows *source,
    uint64_t scene,yyjson_val *glossary,bool parallel,yyjson_doc **out,vr_error *e);
bool vr_subtitle_openai_batch(vr_subtitle_execution *s,const vr_model_provider *model,
    const vr_translation_prompt_profile *profile,const vr_translation_rows *source,yyjson_val *context,
    const char *research,yyjson_val *glossary,yyjson_val *prior_memory,uint64_t scene,const char *key,const char *identity,
    bool enable_summary,bool auto_shrink,bool resume,size_t *width,vr_translation_rows *out,
    yyjson_doc **memory,char **summary,vr_error *e);
#endif
