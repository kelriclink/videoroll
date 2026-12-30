#ifndef VR_AGENT_PARALLEL_H
#define VR_AGENT_PARALLEL_H
#include "videoroll/agent_tools.h"
#include "videoroll/model_provider.h"
/* model must reserve tokens via the runtime, and support parallel calls. */
typedef struct {
    const vr_agent_tools *tools;
    const vr_agent_job *job;
    const vr_model_provider *provider;
    const char *run_id, *fingerprint, *source;
    yyjson_val *base, *known, *glossary;
    unsigned steps, parallelism;
    bool blocking, learn_pending;
    yyjson_doc *(*model)(void *, yyjson_mut_val *, vr_error *);
    void *model_ctx;
} vr_agent_parallel;
yyjson_doc *vr_agent_parallel_run(const vr_agent_parallel *, vr_error *);
#endif
