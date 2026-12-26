#ifndef VIDEOROLL_V2_AUTO_YOUTUBE_DRAFT_H
#define VIDEOROLL_V2_AUTO_YOUTUBE_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_auto_youtube_owner vr_v2_auto_youtube_owner;
typedef enum {VR_V2_IMPORT_HELD=0,VR_V2_IMPORT_REJECTED,VR_V2_IMPORT_UNKNOWN,
    VR_V2_IMPORT_ACK_HELD,VR_V2_IMPORT_READ} vr_v2_import_state;
typedef struct {
    vr_v2_import_state state;
    unsigned status;
    char task_id[37],workflow_id[37]; /* only acknowledged identities */
    bool deduped;
    char *body;
    size_t length;
} vr_v2_import_result;
/* One-use opaque ImportRequest owner. No constructor or route.
 * ACK_HELD/UNKNOWN are not retryable. Caller owns body on READ only. */
bool vr_v2_auto_youtube(vr_v2_auto_youtube_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_import_result *,vr_error *);
#endif
