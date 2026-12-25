#ifndef VIDEOROLL_SUBTITLE_DIAGNOSTIC_TRANSPORT_H
#define VIDEOROLL_SUBTITLE_DIAGNOSTIC_TRANSPORT_H
#include "videoroll/model_client.h"
#include <stdatomic.h>

/* Dormant shared HTTPS POST transport. No route registration or environment
 * enable switch. Normal builds refuse execution before DNS/credentials.
 * Future experimental compile definition requires independent ingress and
 * egress qualification; never pass a request-controlled unchecked endpoint. */
typedef struct {
    vr_model_result model;
    bool attempted, timeout;
} vr_subtitle_diagnostic_result;
void vr_subtitle_diagnostic_result_clear(vr_subtitle_diagnostic_result *);
bool vr_subtitle_diagnostic_https_post(const char *endpoint,const char *token,size_t token_n,
    const char *payload,size_t payload_n,const char *user_agent,uint64_t timeout_ms,
    size_t max_bytes,bool chat,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *error);
#endif
