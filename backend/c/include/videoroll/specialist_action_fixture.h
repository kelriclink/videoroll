#ifndef VR_SPECIALIST_ACTION_FIXTURE_H
#define VR_SPECIALIST_ACTION_FIXTURE_H
#include "videoroll/error.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stddef.h>
typedef struct {const char *data;size_t length;} vr_specialist_text;
/* Dormant projected synthetic decision only. Output is a receipt of
 * local intent/error, never actual search, dispatch, model, DB or route.
 * Conservative holds return false and no output. */
bool vr_specialist_action_fixture(yyjson_val *value,vr_specialist_text term,bool can_search,
    yyjson_mut_doc **output,vr_error *error);
#endif
