#include "videoroll/error.h"

#include <stdio.h>

void vr_error_clear(vr_error *error) {
    if (error == NULL) {
        return;
    }
    error->code = VR_ERROR_NONE;
    error->db_fault = VR_DB_FAULT_NONE;
    error->message[0] = '\0';
    error->system_errno = 0;
    error->retry_after_seconds = 0;
}

void vr_error_set(vr_error *error, vr_error_code code, const char *format, ...) {
    va_list args;

    if (error == NULL) {
        return;
    }
    error->code = code;
    error->db_fault = VR_DB_FAULT_NONE;
    error->system_errno = 0;
    error->retry_after_seconds = 0;
    va_start(args, format);
    (void)vsnprintf(error->message, sizeof(error->message), format, args);
    va_end(args);
}

void vr_error_set_io(vr_error *error, vr_error_code code, int system_errno, const char *message) {
    vr_error_set(error,code,"%s",message);
    if (error) error->system_errno=system_errno;
}
