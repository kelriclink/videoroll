#ifndef VR_AGENT_GATE_FIXTURE_H
#define VR_AGENT_GATE_FIXTURE_H
#include "videoroll/error.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stddef.h>
typedef struct {const char *data;size_t length;} vr_agent_gate_text;
typedef struct {vr_agent_gate_text kind,title;double score;} vr_agent_gate_known;
typedef enum {VR_AGENT_GATE_OK,VR_AGENT_GATE_MISSING_TERMS,VR_AGENT_GATE_HELD} vr_agent_gate_status;
/* Dormant synthetic candidate selection from projected Values and known
 * DTO fields. No actual retrieval, dispatch, model, DB or route. */
vr_agent_gate_status vr_agent_gate_fixture(vr_agent_gate_text source,yyjson_val *result,
    const vr_agent_gate_known *known,size_t known_count,yyjson_mut_doc **output,vr_error *error);
#endif
