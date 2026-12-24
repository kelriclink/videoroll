#include "videoroll/worker_policy.h"
#include <errno.h>
#include <string.h>

static bool media_stage(vr_worker_policy_stage stage) {
    return stage == VR_WORKER_STAGE_DOWNLOAD || stage == VR_WORKER_STAGE_SUBTITLE ||
           stage == VR_WORKER_STAGE_RENDER || stage == VR_WORKER_STAGE_DUBBING;
}

bool vr_worker_interruptible(vr_worker_policy_stage stage,
                             bool remote_renderer_enabled, bool gateway_present) {
    return media_stage(stage) && !remote_renderer_enabled && !gateway_present;
}

static bool prefix(const vr_worker_fault *fault, const char *match) {
    size_t n = strlen(match);
    return fault->message && fault->message_length >= n &&
           memcmp(fault->message, match, n) == 0;
}

static bool exact(const vr_worker_fault *fault, const char *match) {
    return fault->message_length == strlen(match) && prefix(fault, match);
}

static bool contains(const vr_worker_fault *fault, const char *match) {
    size_t n = strlen(match);
    if (!fault->message || fault->message_length < n) return false;
    for (size_t i = 0; i <= fault->message_length - n; ++i)
        if (memcmp(fault->message + i, match, n) == 0) return true;
    return false;
}

const char *vr_worker_infrastructure_reason(vr_worker_policy_stage stage,
                                            const vr_worker_fault *fault) {
    if (!fault || !media_stage(stage)) return NULL;
    if ((fault->kind == VR_WORKER_FAULT_CONFLICT ||
         fault->kind == VR_WORKER_FAULT_UNAVAILABLE) && !fault->message)
        return NULL;
    if (fault->kind == VR_WORKER_FAULT_UNAVAILABLE) {
        if (stage == VR_WORKER_STAGE_SUBTITLE &&
            exact(fault, "ASR GPU admission wait expired"))
            return "ASR GPU admission waiting";
        if ((stage == VR_WORKER_STAGE_SUBTITLE || stage == VR_WORKER_STAGE_DUBBING) &&
            exact(fault, "cuda_gpu_not_ready")) return "GPU not ready";
        if (stage == VR_WORKER_STAGE_DUBBING) {
            if (prefix(fault, "GPU phase admission probe") ||
                exact(fault, "YouDub resident startup timeout")) return "GPU not ready";
            if (exact(fault, "youdub_sqlite_busy")) return "YouDub SQLite busy";
        }
        if (stage == VR_WORKER_STAGE_SUBTITLE &&
            (contains(fault, " HTTP 429") || contains(fault, " HTTP 502") ||
             contains(fault, " HTTP 503") || contains(fault, " HTTP 504")))
            return "subtitle provider temporarily unavailable";
    }
    if (fault->kind == VR_WORKER_FAULT_CONFLICT && stage == VR_WORKER_STAGE_DUBBING &&
        (prefix(fault, "nvidia-smi GPU memory query") ||
         prefix(fault, "nvidia-smi unavailable:") ||
         prefix(fault, "GPU free VRAM is only ") ||
         exact(fault, "resident startup lock busy") ||
         prefix(fault, "YouDub resident process did not become responsive within")))
        return "GPU not ready";
    if (fault->kind == VR_WORKER_FAULT_UPSTREAM &&
        (stage == VR_WORKER_STAGE_DOWNLOAD || stage == VR_WORKER_STAGE_SUBTITLE) &&
        (fault->upstream_connect || fault->upstream_timeout))
        return "upstream connection unavailable";
    if (fault->kind == VR_WORKER_FAULT_IO && fault->io_errno == ENOSPC)
        return "disk space unavailable";
    return NULL;
}
