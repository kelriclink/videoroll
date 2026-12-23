#ifndef VIDEOROLL_SUBTITLE_CONTEXT_MEMORY_H
#define VIDEOROLL_SUBTITLE_CONTEXT_MEMORY_H
#include "videoroll/json.h"

/* GET DTO only from parsed original artifact; no context mutation. Null key
 * means no artifact and emits original empty memory/summary. */
/* Same normalized memory projection used by GET and the future writer. */
bool vr_subtitle_context_memory_normalize(const vr_json_document *doc,vr_json_value value,
                                          char **out,vr_error *error);
bool vr_subtitle_context_response(const vr_json_document *report,
                                  const char *job_id,const char *key,
                                  char **out,vr_error *error);
#endif
