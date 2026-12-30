#ifndef VR_AGENT_TOOLS_H
#define VR_AGENT_TOOLS_H
#include "videoroll/agent_tools_job.h"
#include "videoroll/error.h"
#include "yyjson.h"

/* Inputs are borrowed; returned strings and immutable documents are owned by caller. */
char *vr_agent_research_source(yyjson_val *cues);
yyjson_doc *vr_agent_response_json(yyjson_val *raw);
yyjson_doc *vr_agent_gate_candidates(yyjson_val *raw, const char *source, yyjson_val *known);
yyjson_doc *vr_agent_terms_from_result(yyjson_val *raw, const char *source);
yyjson_doc *vr_agent_suppress_conflicts(yyjson_val *terms, yyjson_val *glossary, yyjson_val *reviewed);
yyjson_doc *vr_agent_merge_result(yyjson_val *base, const char *source, yyjson_val *final_value,
                                  yyjson_val *web, yyjson_val *documents, bool parallel);
bool vr_agent_mentions(const char *source, const char *term);
char *vr_agent_query_key(const char *action, const char *query);
bool vr_agent_provider_identity(const char *kind, const char *endpoint, const char *credential,
                                char out[65]);
yyjson_doc *vr_agent_specialist_decision(yyjson_val *raw, const char *term, bool can_search);

typedef yyjson_doc *(*vr_agent_lookup)(void *, const vr_agent_job *, const char *, const char *,
                                       uint64_t, vr_error *);
typedef struct {
    bool enabled, web_enabled, wiki_enabled, page_enabled;
    bool original_enabled, native_enabled;
    unsigned max_web, top_k;
    const char *target_lang, *domain, *collection;
    const char *conninfo, *endpoint, *api_key;
    /* Read-only search adapters, in original then native order. NULL selects built-in implementation if
     * enabled. */
    vr_agent_lookup original, native;
    void *context;
} vr_agent_tools;
yyjson_doc *vr_agent_retrieve(void *ctx, const vr_agent_job *job, const char *action, const char *query,
                              uint64_t remaining_ms, vr_error *error);
yyjson_doc *vr_agent_reviewed(void *ctx, yyjson_val *terms, vr_error *error);
#define VR_AGENT_TOOL_CALLBACKS                                                                        \
    .research_source = vr_agent_research_source, .response_json = vr_agent_response_json,              \
    .gate_candidates = vr_agent_gate_candidates, .terms_from_result = vr_agent_terms_from_result,      \
    .merge_result = vr_agent_merge_result, .provider_identity = vr_agent_provider_identity,            \
    .mentions = vr_agent_mentions, .query_key = vr_agent_query_key,                                    \
    .suppress_conflicts = vr_agent_suppress_conflicts, .retrieve = vr_agent_retrieve
#endif
