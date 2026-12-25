#ifndef VR_LOCAL_ASR_PLAN_PRIVATE_H
#define VR_LOCAL_ASR_PLAN_PRIVATE_H
#include "videoroll/local_asr_controller.h"
struct vr_local_asr_plan {
    vr_local_asr_artifacts proof;
    vr_local_asr_engine engine;
    char *identity,*request;
    size_t request_length;
    unsigned permits,idle_capacity,idle_seconds,unload_seconds;
    uint64_t timeout_ms;
    bool checkpoint_required,adaptive_held;
};
#endif
