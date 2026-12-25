#ifndef VIDEOROLL_V2_TELEMETRY_DRAFT_H
#define VIDEOROLL_V2_TELEMETRY_DRAFT_H
#include "videoroll/db.h"
#include "videoroll/config.h"
/* Opaque private raw listener/auth and single-client worker proof.
 * No constructor or active route. Fresh response=NULL,length=0,retained=false.
 * A retained owner cannot be replayed or cleared by response delivery. */
typedef struct vr_v2_telemetry_request vr_v2_telemetry_request;
typedef struct {
    unsigned status;
    char *response;
    size_t length;
    bool ownership_uncertain;
} vr_v2_telemetry_result;
void vr_v2_telemetry_read_draft(vr_db_pool *,const vr_config *,
    vr_v2_telemetry_request *,vr_v2_telemetry_result *,vr_error *);
#endif
