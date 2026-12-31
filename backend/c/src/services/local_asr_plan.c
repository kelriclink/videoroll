#define _POSIX_C_SOURCE 200809L
#include "videoroll/local_asr_controller.h"
#include "local_asr_plan_private.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <unicode/utf8.h>

static bool fail(vr_error *e,vr_error_code code,const char *s){vr_error_set(e,code,"%s",s);return false;}
static bool sha(const char *s){return s&&strlen(s)==64U&&strspn(s,"0123456789abcdef")==64U;}
static bool uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }return true;
}
static bool utf8(const char *s){
    if(!s||strlen(s)>INT32_MAX)return false;
    int32_t n=(int32_t)strlen(s);
    for(int32_t i=0;i<n;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,n,cp);if(cp<0)return false;}
    return true;
}
static bool absolute(const char *p){
    if(!p||p[0]!='/'||strlen(p)>4096U||!p[1]||!utf8(p))return false;
    const char *s=p+1;
    while(*s){size_t n=strcspn(s,"/");
        if(!n||(n==1U&&s[0]=='.')||(n==2U&&!memcmp(s,"..",2U)))return false;
        for(size_t i=0;i<n;++i)if((unsigned char)s[i]<0x20U||(unsigned char)s[i]==0x7fU)return false;
        s+=n;if(*s=='/'){++s;if(!*s)return false;}}
    return true;
}
static const char *base(const char *s){const char *p=strrchr(s,'/');return p?p+1:s;}
static bool contains_int8(const char *s){
    for(;*s;++s)if(!strncasecmp(s,"int8",4U))return true;
    return false;
}
static int64_t integer(yyjson_val *o,const char *key,int64_t fallback){
    yyjson_val *v=yyjson_obj_get(o,key);
    if(yyjson_is_sint(v))return yyjson_get_sint(v);
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX)return (int64_t)yyjson_get_uint(v);
    return fallback;
}
static uint64_t unsigned_value(yyjson_val *o,const char *key,uint64_t fallback){
    yyjson_val *v=yyjson_obj_get(o,key);
    if(yyjson_is_uint(v))return yyjson_get_uint(v);
    if(yyjson_is_sint(v)&&yyjson_get_sint(v)>=0)return (uint64_t)yyjson_get_sint(v);
    return fallback;
}
static int64_t clamp_i(int64_t n,int64_t lo,int64_t hi){return n<lo?lo:n>hi?hi:n;}
static unsigned clamp_u(unsigned n,unsigned lo,unsigned hi){return n<lo?lo:n>hi?hi:n;}
static double number(yyjson_val *o,const char *k,double fallback){
    yyjson_val *v=yyjson_obj_get(o,k);
    double n=yyjson_is_num(v)?yyjson_get_num(v):fallback;
    return isfinite(n)?n:fallback;
}
static double clamp_d(double n,double lo,double hi){return n<lo?lo:n>hi?hi:n;}
static bool boolean(yyjson_val *o,const char *k,bool fallback){
    yyjson_val *v=yyjson_obj_get(o,k);return yyjson_is_bool(v)?yyjson_get_bool(v):fallback;
}
static const char *string(yyjson_val *o,const char *k,const char *fallback){
    yyjson_val *v=yyjson_obj_get(o,k);const char *s=yyjson_get_str(v);
    if(!s)return fallback;
    return strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool revision(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,
    uint64_t dev,uint64_t ino,uint64_t bytes,int64_t sec,int64_t ns,bool file){
    yyjson_mut_val *a=yyjson_mut_arr(d);
    return a&&yyjson_mut_arr_append(a,yyjson_mut_uint(d,dev))&&
      yyjson_mut_arr_append(a,yyjson_mut_uint(d,ino))&&
      (!file||yyjson_mut_arr_append(a,yyjson_mut_uint(d,bytes)))&&
      yyjson_mut_arr_append(a,yyjson_mut_sint(d,sec))&&yyjson_mut_arr_append(a,yyjson_mut_sint(d,ns))&&
      yyjson_mut_obj_add_val(d,o,key,a);
}
static bool copy_proof(vr_local_asr_plan *p,const vr_local_asr_artifacts *src){
    /* copy scalar proof first but avoid borrowing string pointers on OOM */
    p->proof=*src;
    p->proof.model_path=p->proof.audio_path=p->proof.job_id=p->proof.language=p->proof.runtime_identity=p->proof.bridge_sha256=NULL;
#define CP(f) do{if(src->f){p->proof.f=strdup(src->f);if(!p->proof.f)return false;}}while(0)
    CP(model_path);CP(audio_path);CP(job_id);CP(language);CP(runtime_identity);CP(bridge_sha256);
#undef CP
    return true;
}
void vr_local_asr_plan_free(vr_local_asr_plan *p){
    if(!p)return;
    free((void*)p->proof.model_path);free((void*)p->proof.audio_path);free((void*)p->proof.job_id);
    free((void*)p->proof.language);free((void*)p->proof.runtime_identity);free((void*)p->proof.bridge_sha256);
    free(p->identity);free(p->request);free(p);
}
const vr_local_asr_artifacts *vr_local_asr_plan_artifacts(const vr_local_asr_plan *p){return p?&p->proof:NULL;}
vr_local_asr_engine vr_local_asr_plan_engine(const vr_local_asr_plan *p){return p?p->engine:VR_LOCAL_ASR_OPENVINO;}
const char *vr_local_asr_plan_identity(const vr_local_asr_plan *p){return p?p->identity:NULL;}
const char *vr_local_asr_plan_request(const vr_local_asr_plan *p,size_t *length){
    if(length)*length=p?p->request_length:0U;return p?p->request:NULL;
}
unsigned vr_local_asr_plan_permits(const vr_local_asr_plan *p){return p?p->permits:0U;}

bool vr_local_asr_prepare(vr_local_asr_engine engine,const vr_local_asr_artifacts *a,
    const vr_local_asr_runtime *runtime,yyjson_val *s,yyjson_val *options,
    uint64_t timeout,vr_local_asr_plan **out,vr_error *e){
    if(!out||!e)return false;
    *out=NULL;vr_error_clear(e);
    if(!a||!runtime||(engine!=VR_LOCAL_ASR_OPENVINO&&engine!=VR_LOCAL_ASR_CUDA)||
       !a->runtime_qualified||!a->model_qualified||!a->audio_qualified||
       !absolute(a->model_path)||!absolute(a->audio_path)||!uuid(a->job_id)||!a->language||
       strlen(a->language)>64U||!utf8(a->language)||!sha(a->runtime_identity)||!a->directory_ino||!a->audio_ino||
       a->directory_mtime_ns<0||a->directory_mtime_ns>=1000000000LL)
        return fail(e,VR_ERROR_UNAVAILABLE,"local ASR ownership proof not qualified");
    bool cuda=engine==VR_LOCAL_ASR_CUDA;
    if(cuda&&(!sha(a->bridge_sha256)||!a->model_ino||!a->model_size||a->model_mtime_ns<0||a->model_mtime_ns>=1000000000LL))
        return fail(e,VR_ERROR_UNAVAILABLE,"CUDA model revision not qualified");
    const char *device=cuda?"cuda":string(s,"openvino_device","GPU");
    const char *precision=cuda?string(s,"cuda_compute_type","float16"):
        runtime->compute_type&&*runtime->compute_type?runtime->compute_type:"int8";
    if(!device||!*device||strlen(device)>128U||!utf8(device)||!precision||strlen(precision)>128U||!utf8(precision))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"local ASR settings invalid");
    if(cuda&&integer(s,"cuda_device_index",0)!=0)
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"CUDA Whisper v1 supports device index 0");
    if(cuda&&strcmp(precision,"float16")&&strcmp(precision,"int8_float16"))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"unsupported CUDA Whisper compute type");
    vr_local_asr_plan *p=calloc(1,sizeof(*p));yyjson_mut_doc *d=yyjson_mut_doc_new(NULL),*key=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL,*k=key?yyjson_mut_obj(key):NULL;
    bool ok=false;
    if(!p||!o||!k||!copy_proof(p,a))goto done;
    p->engine=engine;p->timeout_ms=timeout<1000U?1000U:timeout>1800000U?1800000U:timeout;
    p->permits=!cuda&&clamp_u(runtime->openvino_concurrency,1U,2U)==2U&&contains_int8(base(a->model_path))?1U:2U;
    p->idle_capacity=cuda?1U:clamp_u(runtime->openvino_idle_capacity?runtime->openvino_idle_capacity:2U,1U,2U);
    size_t off=0,device_n=0;
    if(!vr_management_trim_unicode_space(device,strlen(device),&off,&device_n))goto done;
    const char *name=device+off;
    bool cpu=(device_n==3U&&!strncasecmp(name,"CPU",3U))||
        (device_n==8U&&!strncasecmp(name,"OPENVINO",8U))||
        (device_n==9U&&!strncasecmp(name,"OPENVINO:",9U))||
        (device_n==12U&&!strncasecmp(name,"OPENVINO:CPU",12U));
    unsigned cpu_idle=clamp_u(runtime->openvino_cpu_idle_seconds?runtime->openvino_cpu_idle_seconds:300U,1U,600U);
    unsigned gpu_default=cpu_idle<30U?cpu_idle:30U;
    p->idle_seconds=cuda?clamp_u(runtime->cuda_idle_seconds?runtime->cuda_idle_seconds:300U,30U,900U):
        cpu?cpu_idle:clamp_u(runtime->openvino_gpu_idle_seconds?runtime->openvino_gpu_idle_seconds:gpu_default,1U,600U);
    p->adaptive_held=cuda&&runtime->cuda_adaptive_enabled;
    yyjson_mut_doc_set_root(d,o);yyjson_mut_doc_set_root(key,k);
#define S(n,v) if(!yyjson_mut_obj_add_strcpy(d,o,n,v))goto done
#define I(n,v) if(!yyjson_mut_obj_add_int(d,o,n,v))goto done
#define U(n,v) if(!yyjson_mut_obj_add_uint(d,o,n,v))goto done
#define B(n,v) if(!yyjson_mut_obj_add_bool(d,o,n,v))goto done
#define F(n,v) if(!yyjson_mut_obj_add_real(d,o,n,v))goto done
    S("kind","asr");S("engine",cuda?"cuda-whisper":"openvino");S("model_path",a->model_path);S("device",device);S("compute_type",precision);
    S("audio",a->audio_path);S("language",a->language);S("job_id",a->job_id);B("gpu_burst",false);
    if(cuda){
        I("device_index",0);
        if(!revision(d,o,"model_revision",a->model_dev,a->model_ino,a->model_size,a->model_mtime,a->model_mtime_ns,true))goto done;
        S("bridge_revision",a->bridge_sha256);
        I("num_beams",clamp_i(integer(s,"cuda_num_beams",1),1,8));
        I("batch_size",integer(s,"cuda_batch_size",4));B("auto_batch",boolean(s,"cuda_auto_batch",true));
        B("vad_enabled",boolean(s,"cuda_vad_enabled",true));F("vad_threshold",clamp_d(number(s,"cuda_vad_threshold",.5),.1,.95));
        I("vad_min_silence_duration_ms",clamp_i(integer(s,"cuda_vad_min_silence_ms",400),50,5000));
        I("vad_speech_pad_ms",clamp_i(integer(s,"cuda_vad_speech_pad_ms",400),0,2000));
        I("vad_min_speech_duration_ms",clamp_i(integer(s,"cuda_vad_min_speech_ms",0),0,1000));
        F("language_detection_threshold",clamp_d(number(s,"cuda_language_detection_threshold",.5),.1,.99));
        I("language_detection_segments",clamp_i(integer(s,"cuda_language_detection_segments",3),1,10));
        F("hallucination_silence_threshold",clamp_d(number(s,"cuda_hallucination_silence_threshold",2.),.5,5.));
        p->checkpoint_required=boolean(s,"cuda_batch_checkpoint_enabled",true);
        B("batch_checkpoint_enabled",p->checkpoint_required);B("durable_batch_checkpoint",p->checkpoint_required);
        B("multilingual",boolean(s,"cuda_multilingual",false));B("encoder_retry_enabled",boolean(s,"cuda_encoder_retry_enabled",false));
        uint64_t unload=unsigned_value(s,"cuda_idle_unload_seconds",0);p->unload_seconds=(unsigned)(unload>300U?300U:unload);
        U("idle_unload_seconds",p->unload_seconds);
        F("repetition_penalty",clamp_d(number(s,"cuda_repetition_penalty",1.),1.,1.5));
        I("no_repeat_ngram_size",clamp_i(integer(s,"cuda_no_repeat_ngram_size",0),0,10));
        const char *hotwords=string(s,"cuda_hotwords",""),*prompt=string(s,"cuda_initial_prompt","");
        if(!hotwords||!prompt||strlen(hotwords)>4096U||strlen(prompt)>4096U||!utf8(hotwords)||!utf8(prompt))goto done;
        S("hotwords",hotwords);S("initial_prompt",prompt);B("retry_low_confidence",boolean(s,"cuda_retry_low_confidence",true));
        I("retry_beam_size",clamp_i(integer(s,"cuda_retry_beam_size",3),2,5));
    }else{
        I("cpu_threads",clamp_i(runtime->cpu_threads,0,128));I("num_workers",clamp_i(runtime->num_workers,1,128));
        I("num_beams",clamp_i(integer(s,"openvino_num_beams",1),1,32));
        I("max_new_tokens",clamp_i(integer(s,"openvino_max_new_tokens",448),1,2048));
        B("vad_enabled",boolean(s,"openvino_vad_enabled",true));
        double vad=clamp_d(number(s,"openvino_vad_threshold",.5),.1,.95);F("vad_threshold",vad);
        F("timing_vad_threshold",number(options,"groq_vad_threshold",number(options,"vad_threshold",vad)));
    }
#undef S
#undef I
#undef U
#undef B
#undef F
    /* Match model_identity fields incl NULL for missing, with independent
     * configured executable/runtime/lock identity proof from operator. */
    static const char *const fields[]={"kind","engine","model_path","device","compute_type","device_index",
        "bridge_revision","model_revision","cpu_threads","num_workers"};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i){
        yyjson_mut_val *v=yyjson_mut_obj_get(o,fields[i]);
        if(!yyjson_mut_obj_add_val(key,k,fields[i],v?yyjson_mut_val_mut_copy(key,v):yyjson_mut_null(key)))goto done;
    }
    if(!revision(key,k,"directory_revision",a->directory_dev,a->directory_ino,0,a->directory_mtime,a->directory_mtime_ns,false)||
       !yyjson_mut_obj_add_strcpy(key,k,"runtime_identity",a->runtime_identity))goto done;
    if(a->content_sha256[0]&&(!sha(a->content_sha256)||
       !yyjson_mut_obj_add_strcpy(key,k,"content_sha256",a->content_sha256)||
       !yyjson_mut_obj_add_uint(key,k,"preprocessing_revision",1)||
       !yyjson_mut_obj_add_uint(key,k,"output_schema_revision",8)))goto done;
    p->identity=yyjson_mut_write(key,0,NULL);p->request=yyjson_mut_write(d,0,&p->request_length);
    if(!p->identity||!p->request||!p->request_length||p->request_length>256U*1024U)goto done;
    *out=p;p=NULL;ok=true;
done:yyjson_mut_doc_free(d);yyjson_mut_doc_free(key);vr_local_asr_plan_free(p);
    if(!ok)fail(e,VR_ERROR_UNAVAILABLE,"local ASR request/identity exceeds qualified subset");
    return ok;
}
