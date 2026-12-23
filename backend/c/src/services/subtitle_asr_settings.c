#include "videoroll/subtitle_asr_settings.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <unicode/utf8.h>

#define ASR_MAX (4U*1024U*1024U)
typedef struct {const char *s;size_t n;} text;
static const char *env(const char *key,const char *fallback) {
    const char *s=getenv(key);
    if (!s || !*s) return fallback;
    size_t n=strlen(s);
    if (n>INT32_MAX) return fallback;
    for (int32_t i=0;i<(int32_t)n;) {
        UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if (cp<0) return fallback;
    }
    return s;
}
static int64_t env_i(const char *key,int64_t fallback) {
    const char *s=env(key,"");const char *p=s;
    if (*p=='+' || *p=='-') p++;
    if (!*p) return fallback;
    for (;*p;p++) if (*p<'0' || *p>'9') return fallback;
    char *end;errno=0;long long n=strtoll(s,&end,10);
    return errno||*end?fallback:(int64_t)n;
}
static double env_f(const char *key,double fallback) {
    const char *s=env(key,"");char *end;
    if (!*s || strpbrk(s,"xXpP \t\r\n\v\f(")) return fallback;
    double n=strtod(s,&end);
    return end==s||*end?fallback:n;
}
static bool env_b(const char *key,bool fallback) {
    const char *s=env(key,fallback?"true":"false");
    return !strcasecmp(s,"true") || !strcasecmp(s,"yes") || !strcasecmp(s,"on") || !strcmp(s,"1");
}
static vr_json_value field(const vr_json_document *d,vr_json_value obj,const char *k) {
    return vr_json_object_get_value(d,obj,k);
}
static text literal(const char *s) { return (text){s,strlen(s)}; }
static text string(const vr_json_document *d,vr_json_value obj,const char *key,const char *fallback) {
    text t;
    if (!vr_json_value_is_string(d,field(d,obj,key),&t.s,&t.n)) return literal(fallback);
    size_t start=0,len=0;
    if (!vr_management_trim_unicode_space(t.s,t.n,&start,&len) || !len) return literal(fallback);
    return (text){t.s+start,len};
}
static bool eq(text t,const char *s) {return strlen(s)==t.n && !memcmp(t.s,s,t.n);}
static size_t limit(text t,int max) {
    int32_t i=0;
    for (int c=0;i<(int32_t)t.n && c<max;c++) {
        UChar32 cp; U8_NEXT((const uint8_t *)t.s,i,(int32_t)t.n,cp);
        if (cp<0) break;
    }
    return (size_t)i;
}
static int64_t integer(const vr_json_document *d,vr_json_value obj,const char *k,
                       int64_t fallback,int64_t low,int64_t high,bool nonzero) {
    int64_t n;
    if (!vr_json_value_i64(d,field(d,obj,k),&n) || (nonzero && !n)) n=fallback;
    return n<low?low:n>high?high:n;
}
static double number(const vr_json_document *d,vr_json_value obj,const char *k,
                     double fallback,double low,double high) {
    double n;
    if (!vr_json_value_number(d,field(d,obj,k),&n) || !n) n=fallback;
    return n<low?low:n>high?high:n;
}
static bool boolean(const vr_json_document *d,vr_json_value obj,const char *k,bool fallback) {
    bool b;return vr_json_value_is_bool(d,field(d,obj,k),&b)?b:fallback;
}
static bool secret_set(const vr_json_document *d,vr_json_value obj,const char *env_key) {
    const char *s;size_t n;
    return (vr_json_value_is_string(d,field(d,obj,"api_key_enc"),&s,&n) && n>0) || *env(env_key,"");
}
/* No decryption/credential projection. Numeric nonfinite env values match
 * serde_json::json! (null), finite values serialized with double precision. */
static bool set_double(vr_json_document *out,const char *k,double n,vr_error *error) {
    if (!isfinite(n)) return vr_json_object_set_null(out,k,error);
    char raw[64];int len=snprintf(raw,sizeof(raw),"%.17g",n);
    vr_json_document *value=NULL;
    if (len<=0 || len>=(int)sizeof(raw) || !vr_json_parse(raw,(size_t)len,sizeof(raw),&value,error)) return false;
    bool okay=vr_json_object_copy_value(out,k,value,vr_json_root_value(value),error);
    vr_json_document_free(value);return okay;
}
static bool set_url(vr_json_document *out,text t,vr_error *e) {
    if (!t.n) return vr_json_object_set_string(out,"external_whisper_base_url","",0,e);
    size_t start=0,n=0;
    if (!vr_management_trim_unicode_space(t.s,t.n,&start,&n)) return false;
    if (!n) {
        const char fallback[]="https://api.openai.com/v1";
        return vr_json_object_set_string(out,"external_whisper_base_url",fallback,sizeof(fallback)-1,e);
    }
    char *raw=malloc(n+12);
    if (!raw) return false;
    memcpy(raw,t.s+start,n);raw[n]='\0';
    if (!strstr(raw,"://")) {memmove(raw+8,raw,n+1);memcpy(raw,"https://",8);n+=8;}
    while (n && raw[n-1]=='/') raw[--n]='\0';
    const char *scheme=strstr(raw,"://");
    if (!scheme || !strchr(scheme+3,'/')) {memcpy(raw+n,"/v1",4);n+=3;}
    bool okay=vr_json_object_set_string(out,"external_whisper_base_url",raw,limit((text){raw,n},2048),e);
    free(raw);return okay;
}
static bool view(vr_json_document *out,const vr_json_document *d,vr_error *e) {
    vr_json_value r=vr_json_root_value(d);
    text engine=string(d,r,"default_engine",env("SUBTITLE_ASR_ENGINE","cuda-whisper"));
    bool retired=eq(engine,"faster-whisper");
    static const char *const engines[]={"mock","openvino","cuda-whisper","auto-local","external-whisper","groq-whisper","cloudflare-workers-ai"};
    bool valid=false;
    for (size_t i=0;i<sizeof(engines)/sizeof(*engines);i++) if (eq(engine,engines[i])) valid=true;
    if (!valid) engine=literal("cuda-whisper");
    const char *model_default=env("SUBTITLE_WHISPER_MODEL","tiny");
    if (eq(engine,"openvino")) model_default=env("SUBTITLE_OPENVINO_MODEL","whisper-large-v3-int8-ov");
    else if (eq(engine,"cuda-whisper")) model_default=env("SUBTITLE_CUDA_WHISPER_MODEL","large-v3");
    else if (eq(engine,"auto-local")) model_default="large-v3";
    else if (eq(engine,"external-whisper")) model_default=env("SUBTITLE_EXTERNAL_WHISPER_MODEL","whisper-1");
    else if (eq(engine,"groq-whisper")) model_default=env("SUBTITLE_GROQ_WHISPER_MODEL","whisper-large-v3-turbo");
    else if (eq(engine,"cloudflare-workers-ai")) model_default=env("SUBTITLE_CLOUDFLARE_MODEL","@cf/openai/whisper-large-v3-turbo");
    text model=retired?literal(model_default):string(d,r,"default_model",model_default);
    if (eq(engine,"groq-whisper") && !eq(model,"whisper-large-v3") && !eq(model,"whisper-large-v3-turbo")) model=literal(model_default);
    vr_json_value ext=field(d,r,"external_whisper"),groq=field(d,r,"groq_whisper"),cloud=field(d,r,"cloudflare_workers_ai");
    double threshold=number(d,r,"openvino_vad_threshold",env_f("SUBTITLE_OPENVINO_VAD_THRESHOLD",.5),.1,.95),raw_threshold;
    if (vr_json_value_number(d,field(d,r,"openvino_vad_threshold"),&raw_threshold) && raw_threshold!=0 &&
        (raw_threshold<.1 || raw_threshold>.95)) threshold=env_f("SUBTITLE_OPENVINO_VAD_THRESHOLD",.5);
    int64_t batch=integer(d,r,"cuda_batch_size",4,1,8,true);
    if (batch!=1 && batch!=2 && batch!=4 && batch!=8) batch=4;
    int64_t idle=integer(d,r,"cuda_idle_unload_seconds",0,0,300,true);
#define TEXT(k,t,max) do {text x=(t);if (!vr_json_object_set_string(out,k,x.s,limit(x,max),e)) return false;} while (0)
#define INT(k,v) do {if (!vr_json_object_set_i64(out,k,(v),e)) return false;} while (0)
#define NUM(k,v) do {if (!set_double(out,k,(v),e)) return false;} while (0)
#define BOOL(k,v) do {if (!vr_json_object_set_bool(out,k,(v),e)) return false;} while (0)
#define ROOT_TEXT(k,f,max) TEXT(k,string(d,r,k,f),max)
#define ROOT_INT(k,f,lo,hi) INT(k,integer(d,r,k,f,lo,hi,true))
#define ROOT_NUM(k,f,lo,hi) NUM(k,number(d,r,k,f,lo,hi))
#define ROOT_BOOL(k,f) BOOL(k,boolean(d,r,k,f))
    TEXT("default_engine",engine,INT32_MAX);
    ROOT_TEXT("default_language","auto",INT32_MAX);
    TEXT("default_model",model,INT32_MAX);
    ROOT_INT("cuda_device_index",0,0,0);
    ROOT_TEXT("cuda_compute_type","float16",INT32_MAX);
    ROOT_INT("cuda_num_beams",1,1,8);
    INT("cuda_batch_size",batch);
    ROOT_BOOL("cuda_auto_batch",true);
    ROOT_BOOL("cuda_vad_enabled",true);
    ROOT_NUM("cuda_vad_threshold",.5,.1,.95);
    ROOT_INT("cuda_vad_min_silence_ms",400,50,5000);
    ROOT_INT("cuda_vad_speech_pad_ms",400,0,2000);
    ROOT_INT("cuda_vad_min_speech_ms",0,0,1000);
    ROOT_NUM("cuda_language_detection_threshold",.5,.1,.99);
    ROOT_INT("cuda_language_detection_segments",3,1,10);
    ROOT_NUM("cuda_hallucination_silence_threshold",2.0,.5,5.0);
    ROOT_BOOL("cuda_batch_checkpoint_enabled",true);
    ROOT_BOOL("cuda_multilingual",false);
    ROOT_BOOL("cuda_encoder_retry_enabled",false);
    INT("cuda_idle_unload_seconds",idle>=15?idle:0);
    ROOT_NUM("cuda_repetition_penalty",1.0,1.0,1.5);
    ROOT_INT("cuda_no_repeat_ngram_size",0,0,10);
    ROOT_TEXT("cuda_hotwords","",500);
    ROOT_TEXT("cuda_initial_prompt","",1000);
    ROOT_BOOL("cuda_retry_low_confidence",true);
    ROOT_INT("cuda_retry_beam_size",3,2,5);
    ROOT_TEXT("openvino_device",env("SUBTITLE_OPENVINO_DEVICE","GPU"),INT32_MAX);
    ROOT_INT("openvino_num_beams",env_i("SUBTITLE_OPENVINO_NUM_BEAMS",1),1,INT64_MAX);
    ROOT_INT("openvino_max_new_tokens",env_i("SUBTITLE_OPENVINO_MAX_NEW_TOKENS",448),1,INT64_MAX);
    ROOT_BOOL("openvino_vad_enabled",env_b("SUBTITLE_OPENVINO_VAD_ENABLED",true));
    NUM("openvino_vad_threshold",threshold);
    ROOT_TEXT("model_download_proxy","",2048);
    if (!set_url(out,string(d,ext,"base_url",env("SUBTITLE_EXTERNAL_WHISPER_BASE_URL","")),e)) return false;
    TEXT("external_whisper_model",string(d,ext,"model",env("SUBTITLE_EXTERNAL_WHISPER_MODEL","whisper-1")),256);
    BOOL("external_whisper_api_key_set",secret_set(d,ext,"SUBTITLE_EXTERNAL_WHISPER_API_KEY"));
    INT("external_whisper_batch_size",integer(d,ext,"batch_size",env_i("SUBTITLE_EXTERNAL_WHISPER_BATCH_SIZE",1),1,32,true));
    INT("external_whisper_max_concurrency",integer(d,ext,"max_concurrency",env_i("SUBTITLE_EXTERNAL_WHISPER_MAX_CONCURRENCY",1),1,8,true));
    BOOL("external_whisper_vad_enabled",boolean(d,ext,"vad_enabled",env_b("SUBTITLE_EXTERNAL_WHISPER_VAD_ENABLED",true)));
    NUM("external_whisper_vad_threshold",number(d,ext,"vad_threshold",env_f("SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD",.5),.1,.95));
    INT("external_whisper_min_silence_ms",integer(d,ext,"min_silence_ms",env_i("SUBTITLE_EXTERNAL_WHISPER_MIN_SILENCE_MS",2000),50,5000,true));
    INT("external_whisper_speech_pad_ms",integer(d,ext,"speech_pad_ms",env_i("SUBTITLE_EXTERNAL_WHISPER_SPEECH_PAD_MS",400),0,2000,false));
    BOOL("external_whisper_condition_on_previous_text",boolean(d,ext,"condition_on_previous_text",env_b("SUBTITLE_EXTERNAL_WHISPER_CONDITION_ON_PREVIOUS_TEXT",true)));
    NUM("external_whisper_max_segment_seconds",number(d,ext,"max_segment_seconds",env_f("SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_SECONDS",12.),1.,30.));
    INT("external_whisper_max_segment_chars",integer(d,ext,"max_segment_chars",env_i("SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_CHARS",120),10,500,true));
    TEXT("groq_whisper_model",string(d,groq,"model",env("SUBTITLE_GROQ_WHISPER_MODEL","whisper-large-v3-turbo")),256);
    BOOL("groq_whisper_api_key_set",secret_set(d,groq,"SUBTITLE_GROQ_WHISPER_API_KEY"));
    TEXT("cloudflare_workers_ai_account_id",string(d,cloud,"account_id",env("SUBTITLE_CLOUDFLARE_ACCOUNT_ID","")),128);
    TEXT("cloudflare_workers_ai_model",string(d,cloud,"model",env("SUBTITLE_CLOUDFLARE_MODEL","@cf/openai/whisper-large-v3-turbo")),256);
    BOOL("cloudflare_workers_ai_api_key_set",secret_set(d,cloud,"SUBTITLE_CLOUDFLARE_API_KEY"));
#undef TEXT
#undef INT
#undef NUM
#undef BOOL
#undef ROOT_TEXT
#undef ROOT_INT
#undef ROOT_NUM
#undef ROOT_BOOL
    return true;
}
bool vr_subtitle_asr_settings_read(vr_db_pool *db,char **response,vr_error *e) {
    vr_db_result *res=NULL;vr_json_document *raw=NULL,*out=NULL;*response=NULL;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.asr'),'{}'::jsonb)::text",
                            0,NULL,&res,e)) return false;
    size_t n=0;const char *s=vr_db_result_value(res,0,0,&n);
    bool okay=s && vr_json_parse(s,n,ASR_MAX,&raw,e) && vr_json_parse("{}",2,ASR_MAX,&out,e) &&
        view(out,raw,e) && vr_json_write(out,response,&n,e);
    vr_db_result_free(res);vr_json_document_free(raw);vr_json_document_free(out);return okay;
}
