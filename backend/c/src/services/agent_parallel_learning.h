#ifndef VR_AGENT_PARALLEL_LEARNING_H
#define VR_AGENT_PARALLEL_LEARNING_H
#include "agent_provider_cache.h"
#include "videoroll/agent_parallel.h"
typedef struct {
    const vr_agent_parallel *p;
    const char *parent, *child, *term, *reason;
    yyjson_val *candidate, *result;
    char *norm;
    char fingerprint[65], pending[37];
    bool rejected, verified;
    yyjson_doc *cited;
} at_learning;
bool at_verify(at_session *, at_learning *);
bool at_learn(at_session *, at_learning *, yyjson_mut_doc *, yyjson_mut_val *);
bool at_uuid5(const char *, const char *, char[37]);
#endif
