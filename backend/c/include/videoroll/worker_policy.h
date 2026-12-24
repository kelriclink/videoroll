#ifndef VIDEOROLL_WORKER_POLICY_H
#define VIDEOROLL_WORKER_POLICY_H

#include <stdbool.h>
#include <stddef.h>

/* Dormant, typed worker policy. Never classify an HTTP status, log line or
 * flattened vr_error as transport/errno evidence. */
typedef enum {
    VR_WORKER_STAGE_DOWNLOAD,
    VR_WORKER_STAGE_SUBTITLE,
    VR_WORKER_STAGE_RENDER,
    VR_WORKER_STAGE_DUBBING,
    VR_WORKER_STAGE_PUBLISH,
    VR_WORKER_STAGE_CLEANUP
} vr_worker_policy_stage;

typedef enum {
    VR_WORKER_FAULT_OTHER,
    VR_WORKER_FAULT_UNAVAILABLE,
    VR_WORKER_FAULT_CONFLICT,
    VR_WORKER_FAULT_UPSTREAM,
    VR_WORKER_FAULT_IO
} vr_worker_fault_kind;

typedef struct {
    vr_worker_fault_kind kind;
    const char *message;
    size_t message_length; /* explicit span, not NUL-terminated */
    bool upstream_connect;
    bool upstream_timeout;
    int io_errno; /* original OS errno, 0 when absent */
} vr_worker_fault;

bool vr_worker_interruptible(vr_worker_policy_stage stage,
                             bool remote_renderer_enabled, bool gateway_present);
/* Returns immutable original reason or NULL. Caller must independently prove
 * interruptibility, lease ownership and release stage guards before defer. */
const char *vr_worker_infrastructure_reason(vr_worker_policy_stage stage,
                                            const vr_worker_fault *fault);
#endif
