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
    VR_ERROR_LOCK_BUSY,
    VR_ERROR_QUERY_CANCELED,
    VR_ERROR_RATE_LIMITED,
    VR_ERROR_STOPPING
} vr_error_code;

/* Preserve provenance when a service exposes a coarser public code. In
 * particular INTERNAL, LOCK_BUSY and UNAVAILABLE also occur outside SQL. */
typedef enum {
    VR_DB_FAULT_NONE, VR_DB_FAULT_CONNECTION, VR_DB_FAULT_QUERY,
    VR_DB_FAULT_LOCK, VR_DB_FAULT_CANCELED, VR_DB_FAULT_COMMIT_UNKNOWN
} vr_db_fault;

typedef struct {
    vr_error_code code;
    char message[256];
    /* Native syscall errno when the error is an actual OS failure. Zero is
     * not an IO classification; DB/protocol/validation errors stay distinct. */
    int system_errno;
    vr_db_fault db_fault;
    unsigned retry_after_seconds; /* Scoped provider cooldown, zero when unset. */
} vr_error;

void vr_error_clear(vr_error *error);
void vr_error_set(vr_error *error, vr_error_code code, const char *format, ...);
void vr_error_set_io(vr_error *error, vr_error_code code, int system_errno, const char *message);

#endif
