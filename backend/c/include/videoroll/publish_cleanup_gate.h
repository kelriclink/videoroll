#ifndef VIDEOROLL_PUBLISH_CLEANUP_GATE_H
#define VIDEOROLL_PUBLISH_CLEANUP_GATE_H

#include <stdlib.h>
#include <string.h>

/* Keep the supervisor independent of the database-linked dispatcher. */
static inline const char *vr_publish_cleanup_missing_flag(void) {
    static const char *const required[] = {
        "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "VIDEOROLL_V2_C_PUBLISH_CLEANUP"
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        const char *value = getenv(required[i]);
        if (!value || strcmp(value, "true")) return required[i];
    }
    return NULL;
}

#endif
