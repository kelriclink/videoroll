#ifndef VR_ASR_PATHS_H
#define VR_ASR_PATHS_H
#include <stdbool.h>
const char *vr_asr_native_path(void);
const char *vr_asr_cuda_bridge(void);
bool vr_asr_vad_enabled(void);
bool vr_asr_openvino_installed(void);
#endif
