#ifndef VIDEOROLL_MODEL_CLIENT_H
#define VIDEOROLL_MODEL_CLIENT_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>

/* One independently driven, bounded request, no DB access or telemetry write.
 * Initial transport supports numeric IPv4 loopback only; no production route.
 * Owner must drive poll from one thread, and free exactly once. */
typedef struct vr_model_client vr_model_client;
typedef enum {
    VR_MODEL_PENDING=0, VR_MODEL_SUCCESS, VR_MODEL_TRANSPORT_ERROR,
    VR_MODEL_HTTP_ERROR, VR_MODEL_OVERSIZED, VR_MODEL_READ_ERROR,
    VR_MODEL_INVALID_JSON, VR_MODEL_CANCELED, VR_MODEL_LOCAL_ERROR
} vr_model_outcome;
typedef enum {VR_MODEL_REJECT_NONE, VR_MODEL_REJECT_CONTEXT, VR_MODEL_REJECT_THINKING} vr_model_rejection;
typedef struct {
    vr_model_outcome outcome;
    long status;
    bool has_retry_after, oversized_declared;
    double retry_after;
    vr_model_rejection rejection;
    uint64_t elapsed_ms;
    yyjson_doc *envelope; /* Owned internally by client; SSE omits reasoning. */
} vr_model_result;

bool vr_model_decode_chat(const char *raw,size_t size,bool sse,size_t max_bytes,
                          yyjson_doc **envelope,vr_error *error);
vr_model_rejection vr_model_rejected_field(const char *raw,size_t size);
bool vr_model_client_start(const char *endpoint,const char *token,size_t token_length,
                           const char *body,size_t body_length,size_t max_bytes,
                           uint64_t timeout_ms,vr_model_client **out,vr_error *error);
bool vr_model_client_start_with_accept(const char *endpoint,const char *token,size_t token_length,
                                       const char *body,size_t body_length,size_t max_bytes,
                                       uint64_t timeout_ms,bool accept_sse,
                                       vr_model_client **out,vr_error *error);
bool vr_model_client_poll(vr_model_client *client,unsigned wait_ms,vr_error *error);
void vr_model_client_cancel(vr_model_client *client);
const vr_model_result *vr_model_client_result(const vr_model_client *client);
void vr_model_client_free(vr_model_client *client);
#endif
