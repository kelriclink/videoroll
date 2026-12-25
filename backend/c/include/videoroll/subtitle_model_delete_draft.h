#ifndef VIDEOROLL_SUBTITLE_MODEL_DELETE_DRAFT_H
#define VIDEOROLL_SUBTITLE_MODEL_DELETE_DRAFT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
/* Source-only destructive lifecycle; no HTTP caller or qualified owner
 * operator. No path from request may select a root. Both normal endpoints
 * retain the existing preflight and return held when enabled. */
unsigned int vr_subtitle_model_delete_draft(bool embedding,bool authenticated,
    bool canonical_raw_target,bool writes_enabled,const char *name,size_t length,
    const atomic_bool *cancel,const char **response);
#endif
