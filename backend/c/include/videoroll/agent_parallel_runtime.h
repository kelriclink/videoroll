#ifndef VR_AGENT_PARALLEL_RUNTIME_H
#define VR_AGENT_PARALLEL_RUNTIME_H
/* Include only from the worker that links the core runtime. */
#include "videoroll/agent_parallel.h"
#include "videoroll/agent_runtime.h"
typedef struct {
    const vr_agent_runtime *rt;
    const vr_agent_run *run;
} vr_agent_parallel_bridge;
static inline yyjson_doc *vr_agent_parallel_model(void *ctx, yyjson_mut_val *messages, vr_error *e) {
    const vr_agent_parallel_bridge *c = ctx;
    return vr_agent_call_model(c->rt, c->run, messages, e);
}
static inline yyjson_doc *vr_agent_parallel_callback(void *ctx, const vr_agent_runtime *rt,
                                                     const vr_agent_run *run, const char *source,
                                                     vr_error *e) {
    if (!rt || !rt->enabled || !run || !ctx || !rt->gate || rt->parallelism <= 1)
        return NULL;
    vr_agent_tools tools = *(const vr_agent_tools *)ctx;
    tools.target_lang = rt->target_lang;
    tools.domain = rt->domain;
    tools.collection = rt->collection;
    tools.max_web = rt->max_web;
    vr_agent_parallel_bridge bridge = {rt, run};
    vr_agent_parallel p = {.tools = &tools,
                           .job = &rt->job,
                           .provider = rt->provider,
                           .run_id = run->id,
                           .fingerprint = run->fingerprint,
                           .source = source,
                           .base = rt->base,
                           .known = rt->known,
                           .glossary = rt->glossary,
                           .steps = rt->max_steps,
                           .parallelism = rt->parallelism,
                           .blocking = yyjson_is_true(yyjson_obj_get(rt->rag, "research_blocking")),
                           .learn_pending = yyjson_is_true(yyjson_obj_get(rt->rag, "learn_pending")),
                           .model = vr_agent_parallel_model,
                           .model_ctx = &bridge};
    return vr_agent_parallel_run(&p, e);
}
#define VR_AGENT_ALL_TOOL_CALLBACKS                                                                    \
    VR_AGENT_TOOL_CALLBACKS, .reviewed = vr_agent_reviewed, .parallel = vr_agent_parallel_callback
#endif
