#ifndef VIDEOROLL_SUBTITLE_ASS_LAYOUT_H
#define VIDEOROLL_SUBTITLE_ASS_LAYOUT_H
#include <stddef.h>
#include "videoroll/error.h"
#include <stdint.h>
#include <stdbool.h>
/* Render the native display snapshot into an owned, length-delimited ASS script. */
bool vr_subtitle_snapshot_ass(const char *data,size_t length,const char *raw_sha,const uint32_t dimensions[2],
    uint32_t primary,uint32_t secondary,bool overlay_band,char **script,size_t *bytes,vr_error *error);
bool vr_subtitle_cues_ass(const char *cues,size_t length,const uint32_t dimensions[2],
    uint32_t primary,uint32_t secondary,bool overlay_band,char **script,size_t *bytes,vr_error *error);
/* JSON layout and width probe for the compatibility harness. */
int vr_subtitle_ass_layout(const char *raw,size_t length,char **response,vr_error *error);
#endif
