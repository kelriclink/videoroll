#define _POSIX_C_SOURCE 200809L
#include "videoroll/outbox_batch_finished.h"

#include <stdio.h>
#include <stdlib.h>

/* The fake pool may never be used: input/config fences precede all DB I/O. */
struct vr_db_pool { int unused; };

static bool rejects(vr_db_pool *pool, const char *id, vr_error_code expected) {
    vr_error error = {0};
    bool ack = true;
    return !vr_outbox_batch_finished(pool, id, &ack, &error) && !ack && error.code == expected;
}

int main(void) {
    const char id[] = "01234567-89ab-cdef-0123-456789abcdef";
    vr_db_pool pool = {0};
    vr_error error = {0};
    if (setenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "true", 1) != 0 ||
        !rejects(NULL, id, VR_ERROR_INVALID_ARGUMENT) ||
        !rejects(&pool, NULL, VR_ERROR_INVALID_ARGUMENT) ||
        !rejects(&pool, "", VR_ERROR_INVALID_ARGUMENT) ||
        !rejects(&pool, "01234567-89ab-cdef-0123-456789abcdeg", VR_ERROR_INVALID_ARGUMENT) ||
        !rejects(&pool, "01234567.89ab-cdef-0123-456789abcdef", VR_ERROR_INVALID_ARGUMENT) ||
        vr_outbox_batch_finished(&pool, id, NULL, &error) || error.code != VR_ERROR_INVALID_ARGUMENT ||
        unsetenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY") != 0 || !rejects(&pool, id, VR_ERROR_CONFLICT) ||
        setenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "TRUE", 1) != 0 || !rejects(&pool, id, VR_ERROR_CONFLICT) ||
        setenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "false", 1) != 0 || !rejects(&pool, id, VR_ERROR_CONFLICT)) {
        fputs("batch-finished argument or native-only fence failed\n", stderr);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
