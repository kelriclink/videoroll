#ifndef VIDEOROLL_SUBTITLE_CONTEXT_DELTA_H
#define VIDEOROLL_SUBTITLE_CONTEXT_DELTA_H
#include "videoroll/json.h"

/* Pure original manual context delta: before/after are normalized memory
 * documents (vr_subtitle_context_memory_normalize). Outputs owned arrays. */
bool vr_subtitle_context_changed_terms(const vr_json_document *before,
                                       const vr_json_document *after,
                                       char **changed_json,vr_error *error);
/* Segments document may be absent/non-array, same as original missing asset.
 * No filesystem/DB access. Bound aggregate text/term matching work. */
bool vr_subtitle_context_affected_indices(const vr_json_document *changed_terms,
                                          const vr_json_document *segments,
                                          char **indices_json,vr_error *error);
#endif
