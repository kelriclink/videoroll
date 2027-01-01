#ifndef VR_LOCAL_INFERENCE_TRANSPORT_H
#define VR_LOCAL_INFERENCE_TRANSPORT_H
#include "videoroll/json.h"
#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>
ssize_t vr_inference_pipe_write(int fd,const void *buf,size_t n);
bool vr_inference_depth_ok(const unsigned char *p,size_t n);

/* Used only with requests assembled by the device and embedding services.
 * The optional compatibility adapter is strictly embedding-only. */
typedef enum {
    VR_NATIVE_REPLY_OK,
    VR_NATIVE_REPLY_FAILED,
    VR_NATIVE_REPLY_UNREAPED
} vr_native_reply;
vr_native_reply vr_embedding_inference_request(const char *request, size_t length,
    int64_t deadline, const atomic_bool *cancel, vr_json_document **result,
    vr_json_value *value, vr_error *error);
#endif
