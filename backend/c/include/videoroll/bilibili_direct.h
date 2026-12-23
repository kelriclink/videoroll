#ifndef VIDEOROLL_BILIBILI_DIRECT_H
#define VIDEOROLL_BILIBILI_DIRECT_H
#include "videoroll/error.h"
#include <stddef.h>
/* Pure media/mode slice of the direct admission request. Does NOT validate
 * metadata/task/account, authenticate, check filesystem/DB or enqueue. The
 * enclosing admission must enforce enablement and normalized metadata first
 * in original Rust ordering. Output is only the prospective media plan. */
int vr_bilibili_direct_media_plan(const char *json,size_t length,char **response,vr_error *error);
#endif
