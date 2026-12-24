#ifndef VR_AGENT_CONTEXT_FINISH_FIXTURE_H
#define VR_AGENT_CONTEXT_FINISH_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include "yyjson.h"

#define VR_AGENT_FINISH_INPUT_LIMIT (1024U * 1024U)
#define VR_AGENT_FINISH_CUE_LIMIT 100000U
#define VR_AGENT_FINISH_LIST_LIMIT 256U

typedef struct { const char *data; size_t length; } vr_agent_finish_span;
typedef struct { unsigned char id[16]; } vr_agent_finish_id;
typedef struct { vr_agent_finish_span title, marker, snippet; } vr_agent_finish_web;
typedef struct { vr_agent_finish_id id; vr_agent_finish_span content; } vr_agent_finish_doc;
typedef enum { VR_AGENT_FINISH_MERGE, VR_AGENT_FINISH_SERIAL, VR_AGENT_FINISH_PARALLEL } vr_agent_finish_mode;
typedef struct {
    char *prompt;
    size_t prompt_length, evidence_count;
    vr_agent_finish_id evidence[VR_AGENT_FINISH_LIST_LIMIT];
    char digest[65];
} vr_agent_finish_result;

/* Synthetic in-memory cue text only. First24+last24, including overlaps;
 * trims each, drops empty and keeps first 3600 Unicode scalars. */
bool vr_agent_finish_sample(const vr_agent_finish_span *, size_t, char **, size_t *);

/* Positive pure agent merge/final append. No actual corpus, provider,
 * web, query, checkpoint, transport or route. Web marker is inert text.
 * Typed base IDs are copied including duplicates; existing digest ignored.
 * Use reviewed term acceptance only on conservative ASCII/basic-Han/
 * Unicode-whitespace source and identity corpus. Raw display fields may
 * contain any bounded UTF-8, subject to existing term-fixture holds.
 * Initialize the output to zero and clear before reuse; failures publish no
 * partial context. */
bool vr_agent_finish_context(vr_agent_finish_mode, vr_agent_finish_span source,
    yyjson_val *final_value, vr_agent_finish_span base_prompt,
    const vr_agent_finish_id *, size_t, const vr_agent_finish_web *, size_t,
    const vr_agent_finish_doc *, size_t, vr_agent_finish_result *);
void vr_agent_finish_clear(vr_agent_finish_result *);

#endif
