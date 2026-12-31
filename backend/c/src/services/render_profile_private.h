#ifndef VR_RENDER_PROFILE_PRIVATE_H
#define VR_RENDER_PROFILE_PRIVATE_H

#include "videoroll/error.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char *json;
    bool burn_in,soft_sub;
} vr_dispatch_profile;

bool vr_dispatch_profile_resolve(const char *saved,const char *workflow,const char *frozen,
    vr_dispatch_profile *out,vr_error *error);
bool vr_render_font_scales(const char *saved,const char *workflow,uint32_t scales[2],vr_error *error);
/* Only validation of a workflow-owned value sets invalid_override. */
bool vr_subtitle_render_profile_resolve(const char *saved,const char *workflow,
    vr_dispatch_profile *out,uint32_t scales[2],bool *invalid_override,vr_error *error);

#endif
