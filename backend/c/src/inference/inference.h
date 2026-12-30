#ifndef VR_INFERENCE_H
#define VR_INFERENCE_H
#include <yyjson.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#define VR_RATE 16000U
#define VR_SAMPLES (120U*VR_RATE)
#define VR_FRAMES (VR_SAMPLES/512+1)
typedef struct {size_t start,end;} speech_span;
static inline const char *field(yyjson_val *o,const char *name){
    yyjson_val *v=yyjson_obj_get(o,name);
    const char *s=yyjson_get_str(v);
    return s&&strlen(s)==yyjson_get_len(v)?s:"";
}
static inline uint64_t now_ms(void){
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec*1000+(uint64_t)ts.tv_nsec/1000000;
}
bool silero_predict(const float *samples,size_t count,float *probs);
size_t silero_spans(const float *probs,size_t count,float threshold,bool timing,speech_span *spans);
void silero_close(void);
bool whisper_generate(yyjson_val *request,yyjson_mut_doc *doc,yyjson_mut_val *rows,const float *samples,
    const speech_span *spans,size_t count,yyjson_mut_val *diagnostics);
bool whisper_devices(yyjson_mut_doc *doc,yyjson_mut_val *result);
void whisper_close(void);
#endif
