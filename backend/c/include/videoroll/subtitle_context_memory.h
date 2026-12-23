#ifndef VIDEOROLL_SUBTITLE_CONTEXT_MEMORY_H
#define VIDEOROLL_SUBTITLE_CONTEXT_MEMORY_H
#include "videoroll/json.h"

/* GET DTO only from parsed original artifact; no context mutation. Null key
 * means no artifact and emits original empty memory/summary. */
bool vr_subtitle_context_response(const vr_json_document *report,
                                  const char *job_id,const char *key,
                                  char **out,vr_error *error);
#endif
