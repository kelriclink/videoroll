#ifndef VR_ECHO_VIRTUAL_METADATA_H
#define VR_ECHO_VIRTUAL_METADATA_H
#include <stdbool.h>
#include <stddef.h>
/* Test-only virtual metadata projection. Never an output approval. */
typedef struct {
    int status;
    const char *detail;
    bool held, has_duration;
    double duration;
} vr_echo_metadata_result;
vr_echo_metadata_result vr_echo_virtual_metadata(const char *raw,size_t n);
#endif
