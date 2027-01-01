#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

static const char *sibling(const char *key,const char *name,char path[PATH_MAX]){
    const char *value=getenv(key);
    if(value&&*value)return *value=='/'?value:"";
    ssize_t n=readlink("/proc/self/exe",path,PATH_MAX);
    if(n<=0||n>=PATH_MAX)return "";
    path[n]=0;
    char *p=strrchr(path,'/');
    if(!p||(size_t)(p+1-path)+strlen(name)>=PATH_MAX)return "";
    strcpy(p+1,name);return path;
}
const char *vr_asr_native_path(void){
    static _Thread_local char path[PATH_MAX];
    return sibling("VIDEOROLL_C_INFERENCE","videoroll-c-inference",path);
}
const char *vr_embedding_inference_path(void){
    const char *value=getenv("VIDEOROLL_C_EMBEDDING_INFERENCE");
    /* An explicitly empty/invalid override disables, rather than revives, the
     * legacy adapter. Ownership and canonical path checks remain in transport. */
    if(!value)value=getenv("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE");
    return value&&*value=='/'?value:"";
}
const char *vr_asr_cuda_bridge(void){
    static _Thread_local char path[PATH_MAX];
    return sibling("VIDEOROLL_V2_CUDA_ASR_BRIDGE","scripts/native/cuda_asr.py",path);
}
static bool installed(const char *key,const char *fallback,const char *file){
    char path[PATH_MAX];const char *root=getenv(key);
    if(!root||!*root)root=fallback;
    return *root=='/'&&snprintf(path,sizeof path,"%s/%s",root,file)<(int)sizeof path&&!access(path,R_OK);
}
bool vr_asr_vad_enabled(void){
    const char *v=getenv("VIDEOROLL_C_ASR_VAD");
    if(v&&*v)return !strcmp(v,"1");
    const char *key="VIDEOROLL_V2_SILERO_RUNTIME",*root="/opt/videoroll/runtime/silero-v6-ort-1.30.0";
    return !access(vr_asr_native_path(),X_OK)&&installed(key,root,"silero_vad_v6.onnx")&&installed(key,root,"libonnxruntime.so");
}
bool vr_asr_openvino_installed(void){
    return !access(vr_asr_native_path(),X_OK)&&installed("VIDEOROLL_V2_OPENVINO_RUNTIME",
        "/opt/videoroll/runtime/openvino-2026.4.1","runtime/lib/intel64/libopenvino_genai_c.so");
}
