#ifndef VR_MODEL_UPLOAD_STREAM_H
#define VR_MODEL_UPLOAD_STREAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

typedef struct vr_model_upload_stream vr_model_upload_stream;
int vr_model_upload_stream_start(atomic_uint *inflight, const char *name, const char *boundary,
    uint64_t content_length, vr_model_upload_stream **out);
int vr_model_upload_stream_feed(vr_model_upload_stream *, const void *, size_t, bool *pause);
bool vr_model_upload_stream_finish(vr_model_upload_stream *);
bool vr_model_upload_stream_low_water(vr_model_upload_stream *);
bool vr_model_upload_stream_result(vr_model_upload_stream *, unsigned *, const char **body, const char **detail);
void vr_model_upload_stream_cancel(vr_model_upload_stream **);
#endif
