#ifndef VIDEOROLL_BILIBILI_BROWSER_BRIDGE_H
#define VIDEOROLL_BILIBILI_BROWSER_BRIDGE_H
#include "videoroll/config.h"
#include "videoroll/db.h"

/* Only an actual qualified ingress can ever construct this opaque request.
 * This port intentionally has no constructor, no HTTP caller or route. */
typedef struct vr_bili_browser_request vr_bili_browser_request;
typedef struct {
    unsigned status;
    const char *content_type,*allow,*body;
    char *owned_body; /* only this pointer is released by clear */
} vr_bili_browser_result;
void vr_bili_browser_result_clear(vr_bili_browser_result *result);
/* Fresh empty result required. Normal build hard-refuses 501 before input,
 * auth, DB, body or provider. No arbitrary raw header or HMAC fallback. */
void vr_bili_browser_dispatch(vr_db_pool *db,const vr_config *config,
    const vr_bili_browser_request *request,vr_bili_browser_result *result);
#endif
