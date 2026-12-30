#ifndef VR_MODEL_CLIENT_PRIVATE_H
#define VR_MODEL_CLIENT_PRIVATE_H

#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"

/* Use the provider resolved from server-side settings. */
bool vr_model_client_start_configured(const vr_model_provider *,const char *body,
    size_t length,size_t limit,uint64_t timeout,vr_model_client **,vr_error *);
void vr_model_client_take_result(vr_model_client *,vr_model_result *);
#endif
