#ifndef VIDEOROLL_LOCAL_RENDER_POLICY_H
#define VIDEOROLL_LOCAL_RENDER_POLICY_H
#include <stddef.h>
#include "videoroll/error.h"
/* Dormant pure synthetic policy_get, choose_codec, device_profile.
 * Fictional typed row/profile/capacity only: no DB, environment, actual
 * devices, renderer, update/control, queue, network or route. Owned JSON. */
int vr_local_render_policy(const char *raw,size_t length,char **response,vr_error *error);
#endif
