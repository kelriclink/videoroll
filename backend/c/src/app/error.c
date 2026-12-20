#include "videoroll/error.h"

#include <stdio.h>

void vr_error_clear(vr_error *error) {
    if (error == NULL) {
        return;
    }
    error->code = VR_ERROR_NONE;
    error->message[0] = '\0';
}

void vr_error_set(vr_error *error, vr_error_code code, const char *format, ...) {
    va_list args;

    if (error == NULL) {
        return;
    }
    error->code = code;
    va_start(args, format);
    (void)vsnprintf(error->message, sizeof(error->message), format, args);
    va_end(args);
}
