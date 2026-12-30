#ifndef VR_SUBTITLE_ASR_STATUS_H
#define VR_SUBTITLE_ASR_STATUS_H
#include <yyjson.h>
#include <sys/types.h>
#include <stdbool.h>
#define VR_ASR_STATUS_FILE ".videoroll-c-asr.json"
void vr_asr_status_begin(bool cuda,const char *job,yyjson_val *local);
bool vr_asr_status_running(bool cuda,yyjson_val *local);
void vr_asr_status_end(bool cuda,yyjson_doc *result,bool canceled,bool expired);
void vr_asr_status_publish(pid_t ov,pid_t cuda,pid_t vad,yyjson_doc *metrics,bool force);
void vr_asr_status_close(void);
long vr_asr_cuda_idle_seconds(void);
bool vr_asr_overlap_enabled(void);
bool vr_asr_adaptive_enabled(void);
#endif
