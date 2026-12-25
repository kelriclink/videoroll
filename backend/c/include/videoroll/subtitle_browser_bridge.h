#ifndef VIDEOROLL_SUBTITLE_BROWSER_BRIDGE_H
#define VIDEOROLL_SUBTITLE_BROWSER_BRIDGE_H
#include "videoroll/config.h"
#include "videoroll/db.h"
/* Private immutable listener proof + owned worker request. No constructor,
 * no active route. Existing B116 classifier is only a dispatch intent. */
typedef struct vr_subtitle_browser_request vr_subtitle_browser_request;
typedef struct {
    unsigned status;const char *content_type,*allow,*body;
    char *owned_body; /* only this pointer released by clear */
} vr_subtitle_browser_result;
void vr_subtitle_browser_result_clear(vr_subtitle_browser_result *);
/* Fresh empty result. Normal build refuses before input/auth/DB/IO.
 * Caller must own request until bounded off-reactor dispatch completes. */
void vr_subtitle_browser_dispatch(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_result *);
#endif
