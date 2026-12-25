#ifndef VIDEOROLL_MODEL_DOWNLOAD_ROUTE_H
#define VIDEOROLL_MODEL_DOWNLOAD_ROUTE_H
#include "videoroll/model_snapshot_operator.h"
/* Future worker route adapter, not registered on network. Caller zeroes
 * result; body owned when present. Never overwrite retained/uncertain
 * result, confirmed promotion evidence or prior response; status is not inventory/full verification. */
typedef struct {
    unsigned status;bool plain;
    char *body;
    const char *detail;
    vr_snapshot_staging_result staging;
} vr_model_download_route_result;
bool vr_model_download_route_execute(bool embedding,const char *request,size_t length,
    const vr_snapshot_operator_input *owner,int64_t monotonic_deadline,const atomic_bool *,
    vr_model_download_route_result *);
#endif
