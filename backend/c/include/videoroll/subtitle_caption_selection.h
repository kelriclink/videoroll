#ifndef VIDEOROLL_SUBTITLE_CAPTION_SELECTION_H
#define VIDEOROLL_SUBTITLE_CAPTION_SELECTION_H
#include <stddef.h>
#include "videoroll/error.h"
/* Select from supplied YouTube metadata. The input is {info,target,mode} with
 * mode already validated as off/target/auto_source. Success JSON is either
 * Selection or null. No metadata acquisition, media or transport. */
int vr_subtitle_caption_selection(const char *raw,size_t length,char **response,vr_error *error);
#endif
