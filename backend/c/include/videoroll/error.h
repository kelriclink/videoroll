#ifndef VIDEOROLL_ERROR_H
#define VIDEOROLL_ERROR_H

#include <stdarg.h>
#include <stddef.h>

typedef enum {
    VR_ERROR_NONE = 0,
    VR_ERROR_INVALID_ARGUMENT,
    VR_ERROR_INVALID_CONFIGURATION,
    VR_ERROR_OUT_OF_MEMORY,
    VR_ERROR_NOT_FOUND,
    VR_ERROR_INTERNAL,
    VR_ERROR_CONFLICT,
    VR_ERROR_UNAVAILABLE,
    VR_ERROR_LOCK_BUSY
} vr_error_code;

typedef struct {
    vr_error_code code;
    char message[256];
} vr_error;

void vr_error_clear(vr_error *error);
void vr_error_set(vr_error *error, vr_error_code code, const char *format, ...);

#endif
