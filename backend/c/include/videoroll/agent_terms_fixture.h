#ifndef VR_AGENT_TERMS_FIXTURE_H
#define VR_AGENT_TERMS_FIXTURE_H
#include <stddef.h>
#include <stdbool.h>
#include "videoroll/error.h"
#include "yyjson.h"
/* Dormant synthetic projected Value terms acceptance and explicit glossary
 * suppression only. Output owns accepted/survivors arrays; no lookup or
 * actual model, corpus, persistence, dispatch or route. Holds return NULL. */
bool vr_agent_terms_fixture(const char *source,size_t source_length,yyjson_val *result,
    yyjson_val *glossary,yyjson_mut_doc **output,vr_error *error);
#endif
