#ifndef VR_WIKI_RESPONSE_FIXTURE_H
#define VR_WIKI_RESPONSE_FIXTURE_H
#include "videoroll/error.h"
#include "yyjson.h"
#include <stdbool.h>
/* Dormant synthetic projected response decoder. Output is either the
 * evidence array or original local error receipt; false is conservative
 * hold. Derived numeric URL is text only, no actual lookup/network. */
bool vr_wiki_response_fixture(yyjson_val *,yyjson_mut_doc **,vr_error *);
#endif
