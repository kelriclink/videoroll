#ifndef VIDEOROLL_AGENT_RUNTIME_H
#define VIDEOROLL_AGENT_RUNTIME_H
#include "videoroll/db.h"
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"

/* Worker-only, synchronous. No route or scheduler enables this interface. */
#include "videoroll/agent_tools_job.h"
struct vr_agent_runtime;
struct vr_agent_run;

typedef struct {
    /* All inputs are borrowed. Returned strings use free(), returned documents
     * use yyjson_doc_free(). retrieve returns a bounded SearchHit/WebEvidence
     * array. reviewed returns the currently approved hits for these terms. */
    char *(*research_source)(yyjson_val *cues);
    yyjson_doc *(*response_json)(yyjson_val *envelope);
    yyjson_doc *(*gate_candidates)(yyjson_val *, const char *, yyjson_val *);
    yyjson_doc *(*terms_from_result)(yyjson_val *, const char *);
    yyjson_doc *(*suppress_conflicts)(yyjson_val *, yyjson_val *, yyjson_val *);
    yyjson_doc *(*merge_result)(yyjson_val *, const char *, yyjson_val *, yyjson_val *, yyjson_val *, bool);
    bool (*provider_identity)(const char *, const char *, const char *, char[65]);
    bool (*mentions)(const char *, const char *);
    char *(*query_key)(const char *action, const char *query);
    yyjson_doc *(*retrieve)(void *, const vr_agent_job *, const char *, const char *, uint64_t, vr_error *);
    yyjson_doc *(*reviewed)(void *, yyjson_val *terms, vr_error *);
    /* Optional trusted worker transport. Return an owned bounded, decoded
     * envelope in result for success; never retry inside this callback. */
    bool (*request)(void *, const vr_model_provider *, const char *body, size_t length, uint64_t timeout_ms,
                    vr_model_result *result, vr_error *);
    yyjson_doc *(*parallel)(void *, const struct vr_agent_runtime *, const struct vr_agent_run *,
                            const char *, vr_error *);
} vr_agent_callbacks;

typedef struct vr_agent_runtime {
    bool enabled; /* zero-init denies before any I/O */
    vr_db_pool *db;
    vr_agent_job job;
    const vr_model_provider *provider;
    const char *collection, *target_lang, *domain, *query;
    yyjson_val *rag, *original, *glossary, *cues, *base, *known;
    unsigned max_steps, max_web, timeout_seconds, parallelism;
    bool gate;
    vr_agent_callbacks tools;
    void *ctx;
} vr_agent_runtime;

/* Durable identity. Workflow-wide budget is never reset on a cache miss. */
typedef struct vr_agent_run {
    char id[37], fingerprint[65];
} vr_agent_run;
yyjson_doc *vr_agent_call_model(const vr_agent_runtime *, const vr_agent_run *, yyjson_mut_val *messages,
                                vr_error *);
bool vr_agent_lease(const vr_agent_runtime *, vr_error *);
bool vr_agent_reserve_model_tokens(const vr_agent_runtime *, const vr_agent_run *, uint64_t input,
                                   uint64_t output, uint64_t *remaining_ms, vr_error *);
bool vr_agent_observe_model_usage(const vr_agent_runtime *, const vr_agent_run *, uint64_t reserved,
                                  yyjson_val *usage, const uint64_t *price, vr_error *);
/* Output is a newly owned ResearchContext on success, NULL otherwise. */
bool vr_agent_runtime_run(const vr_agent_runtime *, yyjson_doc **context, vr_error *);
#endif
