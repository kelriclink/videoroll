#ifndef VIDEOROLL_TRANSLATION_PROMPT_H
#define VIDEOROLL_TRANSLATION_PROMPT_H
#include "videoroll/model_provider.h"
#include "videoroll/translation_batch.h"
#include "videoroll/error.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

typedef struct {
    const char *target_lang,*style;
    size_t target_lang_length,style_length;
} vr_translation_prompt_profile;
/* Original style preset expansion, borrowed input or static preset. */
const char *vr_translation_style_instruction(const char *style,size_t length,size_t *out_length);
/* Pure original estimate: max(Unicode scalars, ceil(UTF8 bytes/2)) per
 * string message content; nonstring content ignored. */
bool vr_translation_prompt_tokens(yyjson_val *messages,uint64_t *tokens,vr_error *error);
uint64_t vr_translation_input_budget(uint64_t window,bool has_output,uint64_t output);
/* Original no-batch-context branch. Returned body is pre-translation_chat options. */
bool vr_translation_batch_prompt(const vr_model_provider *provider,const vr_translation_prompt_profile *profile,
                                  const vr_translation_rows *batch,const char *research,size_t research_length,
                                  yyjson_mut_doc **out,vr_error *error);
/* Context-enabled original branch. Raw JSON is length-aware and bounded;
 * JSON null is a present context, not an absent context. No persisted mutation.
 * Hard plan is a distinct system message; context reference has no duplicate
 * hard plan. Unknown context window uses original 32768 fitting reserve. */
bool vr_translation_context_prompt(const vr_model_provider *provider,const vr_translation_prompt_profile *profile,
                                    const vr_translation_rows *batch,const char *research,size_t research_length,
                                    const char *context,size_t context_length,bool enable_summary,
                                    yyjson_mut_doc **out,vr_error *error);
/* Full pure targeted repair payload. If no nonnumeric issue targets a valid
 * row, needed=false/out=NULL (caller retains draft; no model attempt).
 * No I/O, no actual model, no caller lease checks here. */
bool vr_translation_repair_prompt(const vr_model_provider *provider,const vr_translation_prompt_profile *profile,
                                   const vr_translation_rows *batch,const vr_translation_rows *draft,
                                   yyjson_val *plan,yyjson_val *issues,bool *needed,yyjson_mut_doc **out,vr_error *error);
#endif
