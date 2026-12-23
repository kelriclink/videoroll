#ifndef VIDEOROLL_TRANSLATION_MEMORY_H
#define VIDEOROLL_TRANSLATION_MEMORY_H
#include "videoroll/translation_batch.h"
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>

/* Pure grounded rolling context merge. Base/update are bounded JSON values;
 * caller owns returned document. parallel keeps established target/summary
 * style fields per original merge_parallel_context. No glossary mutation
 * (call protect separately), no I/O/worker/model. Caller must enforce original
 * complete-response gate before learning from a subtitle response. */
bool vr_translation_memory_merge(const char *base,size_t base_length,const char *update,size_t update_length,
                                  const vr_translation_rows *batch,uint64_t scene_id,bool parallel,
                                  yyjson_mut_doc **out,vr_error *error);
/* Original running summary trim and Unicode 2000-character cap. A disabled
 * summary, missing/non-string field or ineligible response produces "". */
bool vr_translation_running_summary(yyjson_val *response,bool enabled,bool eligible,char **out,size_t *length,
                                     vr_error *error);
#endif
