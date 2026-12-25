#ifndef VR_LOCAL_INFERENCE_DEVICES_H
#define VR_LOCAL_INFERENCE_DEVICES_H
#include "videoroll/json.h"
#include <stdatomic.h>
/* Fixed nonresident devices exchange only. Caller owns returned document.
 * No user request fields, model identity or executable arguments accepted. */
bool vr_local_inference_devices(const atomic_bool *cancel,vr_json_document **result,
    vr_json_value *value,vr_error *error);
#endif
