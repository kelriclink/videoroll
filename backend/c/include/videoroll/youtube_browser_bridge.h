#ifndef VIDEOROLL_YOUTUBE_BROWSER_BRIDGE_H
#define VIDEOROLL_YOUTUBE_BROWSER_BRIDGE_H
#include "videoroll/config.h"
#include "videoroll/db.h"

/* Only a future independently qualified raw ingress can construct this
 * opaque request; no constructor/caller/HTTP route exists in this port. */
typedef struct vr_youtube_browser_request vr_youtube_browser_request;
typedef struct {
    unsigned status;
    const char *content_type,*allow,*body;
    char *owned_body;
} vr_youtube_browser_result;
void vr_youtube_browser_result_clear(vr_youtube_browser_result *result);
/* Fresh empty result required; normal build returns 501 before any work.
 * No raw target inferred from decoded LWS URI, no internal HMAC fallback. */
void vr_youtube_browser_dispatch(vr_db_pool *db,const vr_config *config,
    const vr_youtube_browser_request *request,vr_youtube_browser_result *result);
#endif
