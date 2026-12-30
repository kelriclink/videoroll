#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include "videoroll/subtitle_asr_settings.h"
#include "videoroll/subtitle_asr_execution.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include "subtitle_asr_stored_json.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>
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
static bool set_double(vr_json_document *out,const char *k,double n,
                       bool preserve_real,vr_error *error) {
    if (!isfinite(n)) return vr_json_object_set_null(out,k,error);
    char raw[64];int len=snprintf(raw,sizeof(raw),"%.17g",n);
    vr_json_document *value=NULL;
    if (len<=0 || len>=(int)sizeof(raw)) return false;
    /* GET Rust DTO fields use f64, including real integral values and -0.0.
     * Keep the historical write-response projection unchanged. */
    if (preserve_real && !strpbrk(raw,".eE")) {
        if ((size_t)len+2U>=sizeof(raw)) return false;
        memcpy(raw+len,".0",3U);len+=2;
    }
    if (!vr_json_parse(raw,(size_t)len,sizeof(raw),&value,error)) return false;
    bool okay=vr_json_object_copy_value(out,k,value,vr_json_root_value(value),error);
    vr_json_document_free(value);return okay;
}
static char *normalize_url(text t,size_t *length) {
    size_t start=0,n=0;
    if (!vr_management_trim_unicode_space(t.s,t.n,&start,&n)) return NULL;
    if (!n) {
        const char fallback[]="https://api.openai.com/v1";
        char *raw=malloc(sizeof(fallback));
        if (raw) memcpy(raw,fallback,sizeof(fallback));
        *length=sizeof(fallback)-1;return raw;
    }
    char *raw=malloc(n+12);
    if (!raw) return NULL;
    memcpy(raw,t.s+start,n);raw[n]='\0';
    /* Use span boundaries, including embedded NULs (PG rejects those). */
    size_t scheme_at=n;
    for (size_t i=0;i+3<=n;i++) if (!memcmp(raw+i,"://",3)) {scheme_at=i;break;}
    if (scheme_at==n) {memmove(raw+8,raw,n+1);memcpy(raw,"https://",8);n+=8;scheme_at=5;}
    while (n && raw[n-1]=='/') raw[--n]='\0';
    if (scheme_at+3>n || !memchr(raw+scheme_at+3,'/',n-scheme_at-3)) {memcpy(raw+n,"/v1",4);n+=3;}
    *length=n;return raw;
}
static bool set_url(vr_json_document *out,text t,vr_error *e) {
    if (!t.n) return vr_json_object_set_string(out,"external_whisper_base_url","",0,e);
    size_t n;char *raw=normalize_url(t,&n);
    if (!raw) return false;
    bool okay=vr_json_object_set_string(out,"external_whisper_base_url",raw,limit((text){raw,n},2048),e);
    free(raw);return okay;
}
bool vr_subtitle_asr_project(vr_json_document *out,const vr_json_document *d,bool preserve_reals,vr_error *e) {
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
#define NUM(k,v) do {if (!set_double(out,k,(v),preserve_reals,e)) return false;} while (0)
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
bool vr_subtitle_asr_external_diagnostic_view(const char *raw,size_t length,char **response,vr_error *e){
    if(!response||*response||!raw)return false;
    vr_json_document *d=NULL,*out=NULL;size_t n=0;
    bool ok=vr_asr_stored_json_parse(raw,length,ASR_MAX,&d,e)&&vr_json_parse("{}",2,ASR_MAX,&out,e);
    if(ok){
        vr_json_value ext=field(d,vr_json_root_value(d),"external_whisper");
        ok=set_url(out,string(d,ext,"base_url",env("SUBTITLE_EXTERNAL_WHISPER_BASE_URL","")),e)&&
           vr_json_object_set_i64(out,"external_whisper_batch_size",integer(d,ext,"batch_size",env_i("SUBTITLE_EXTERNAL_WHISPER_BATCH_SIZE",1),1,32,true),e)&&
           vr_json_object_set_bool(out,"external_whisper_vad_enabled",boolean(d,ext,"vad_enabled",env_b("SUBTITLE_EXTERNAL_WHISPER_VAD_ENABLED",true)),e)&&
           set_double(out,"external_whisper_vad_threshold",number(d,ext,"vad_threshold",env_f("SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD",.5),.1,.95),true,e)&&
           vr_json_object_set_i64(out,"external_whisper_min_silence_ms",integer(d,ext,"min_silence_ms",env_i("SUBTITLE_EXTERNAL_WHISPER_MIN_SILENCE_MS",2000),50,5000,true),e)&&
           vr_json_object_set_i64(out,"external_whisper_speech_pad_ms",integer(d,ext,"speech_pad_ms",env_i("SUBTITLE_EXTERNAL_WHISPER_SPEECH_PAD_MS",400),0,2000,false),e)&&
           vr_json_object_set_bool(out,"external_whisper_condition_on_previous_text",boolean(d,ext,"condition_on_previous_text",env_b("SUBTITLE_EXTERNAL_WHISPER_CONDITION_ON_PREVIOUS_TEXT",true)),e)&&
           vr_json_write(out,response,&n,e);
    }
    vr_json_document_free(d);vr_json_document_free(out);return ok;
}
bool vr_subtitle_asr_settings_read(vr_db_pool *db,char **response,vr_error *e) {
    vr_db_result *res=NULL;vr_json_document *raw=NULL,*out=NULL;*response=NULL;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.asr'),'{}'::jsonb)::text",
                            0,NULL,&res,e)) return false;
    size_t n=0;const char *s=vr_db_result_value(res,0,0,&n);
    bool okay=s && vr_asr_stored_json_parse(s,n,ASR_MAX,&raw,e) && vr_json_parse("{}",2,ASR_MAX,&out,e) &&
        vr_subtitle_asr_project(out,raw,true,e) && vr_json_write(out,response,&n,e);
    vr_db_result_free(res);vr_json_document_free(raw);vr_json_document_free(out);return okay;
}

/* The legacy settings endpoint reports runtime *configuration*, not health
 * or model availability. No subprocess is launched to query these flags. */
static bool regular_file(const char *path) {
    struct stat st;
    return stat(path,&st)==0 && S_ISREG(st.st_mode);
}
static bool cgroup_path_safe(const char *p) {
    if (*p!='/') return false;
    while (*p) {
        if (*p=='/') p++;
        const char *end=strchr(p,'/');
        size_t n=end?(size_t)(end-p):strlen(p);
        if ((n==1 && p[0]=='.') || (n==2 && p[0]=='.' && p[1]=='.')) return false;
        p+=n;
    }
    return true;
}
static bool read_quota_value(const char *path,uint64_t *value) {
    FILE *file=fopen(path,"r");
    if (!file) return false;
    char line[128];
    bool okay=fgets(line,sizeof(line),file)!=NULL;
    fclose(file);
    if (!okay || line[0]<'0' || line[0]>'9') return false;
    char *end;errno=0;unsigned long long n=strtoull(line,&end,10);
    if (errno || end==line || (*end!='\n' && *end!='\0')) return false;
    *value=(uint64_t)n;return true;
}
/* Linux cgroup quota is a floor limit in whole cores, not a throughput
 * measurement. Consult kernel-generated procfs/cgroupfs only, bounded
 * path and hierarchy; non-standard v1 mount locations fall back to affinity. */
static uint64_t cgroup_cpu_limit(void) {
    FILE *file=fopen("/proc/self/cgroup","r");
    if (!file) return UINT64_MAX;
    char line[PATH_MAX],group[PATH_MAX]={0};
    bool v1=false;
    for (int i=0;i<128 && fgets(line,sizeof(line),file);i++) {
        char *end=strchr(line,'\n');
        if (!end) continue;
        *end='\0';
        char *controllers=strchr(line,':');
        if (!controllers) continue;
        char *path=strchr(controllers+1,':');
        if (!path) continue;
        *controllers++='\0';*path++='\0';
        if (!cgroup_path_safe(path)) continue;
        if (!*controllers) {
            if (!v1) memcpy(group,path,strlen(path)+1);
        } else {
            char *save=NULL;
            for (char *c=strtok_r(controllers,",",&save);c;c=strtok_r(NULL,",",&save)) {
                if (!strcmp(c,"cpu")) {
                    memcpy(group,path,strlen(path)+1);v1=true;break;
                }
            }
        }
    }
    fclose(file);
    if (!*group) return UINT64_MAX;
    static const char *const mounts[]={"/sys/fs/cgroup","/sys/fs/cgroup/cpu","/sys/fs/cgroup/cpu,cpuacct"};
    char dir[PATH_MAX],path[PATH_MAX];
    const char *mount=NULL;
    for (size_t i=v1?1:0;i<(v1?3U:1U);i++) {
        int n=snprintf(dir,sizeof(dir),"%s%s",mounts[i],strcmp(group,"/")?group:"");
        if (n<0 || (size_t)n>=sizeof(dir)) continue;
        if (v1) {
            struct stat st;
            if (stat(dir,&st)==0 && S_ISDIR(st.st_mode)) {mount=mounts[i];break;}
        } else {
            n=snprintf(path,sizeof(path),"%s/cgroup.controllers",dir);
            if (n>0 && (size_t)n<sizeof(path) && regular_file(path)) {mount=mounts[i];break;}
        }
    }
    if (!mount) return UINT64_MAX;
    const size_t mount_len=strlen(mount);
    uint64_t quota=UINT64_MAX;
    for (int depth=0;depth<128;depth++) {
        uint64_t max=0,period=0;
        bool found=false;
        if (v1) {
            int n=snprintf(path,sizeof(path),"%s/cpu.cfs_quota_us",dir);
            if (n>0 && (size_t)n<sizeof(path) && read_quota_value(path,&max)) {
                n=snprintf(path,sizeof(path),"%s/cpu.cfs_period_us",dir);
                found=n>0 && (size_t)n<sizeof(path) && read_quota_value(path,&period);
            }
        } else {
            int n=snprintf(path,sizeof(path),"%s/cpu.max",dir);
            file=n>0 && (size_t)n<sizeof(path)?fopen(path,"r"):NULL;
            if (file) {
                unsigned long long x,y;
                if (fgets(line,sizeof(line),file) && line[0]>='0' && line[0]<='9' &&
                    sscanf(line,"%llu %llu",&x,&y)==2) {max=(uint64_t)x;period=(uint64_t)y;found=true;}
                fclose(file);
            }
        }
        if (found && period && max/period<quota) quota=max/period;
        if (strlen(dir)<=mount_len) break;
        char *slash=strrchr(dir,'/');
        if (!slash || (size_t)(slash-dir)<mount_len) break;
        *slash='\0';
    }
    return quota?quota:1;
}
static int64_t effective_cpu_threads(void) {
    cpu_set_t mask;CPU_ZERO(&mask);
    long count=0;
    if (sched_getaffinity(0,sizeof(mask),&mask)==0) count=CPU_COUNT(&mask);
    if (count<=0) count=sysconf(_SC_NPROCESSORS_ONLN);
    if (count<=0) return 4;
    uint64_t quota=cgroup_cpu_limit();
    return (uint64_t)count<quota?count:(int64_t)quota;
}
bool vr_subtitle_runtime_settings_read(vr_db_pool *db,char **response,vr_error *e) {
    /* Use the same public ASR projection, then expose only the legacy DTO
     * fields. Raw credentials never enter this second serialization. */
    char *asr=NULL;*response=NULL;
    vr_json_document *in=NULL,*out=NULL;
    if (!vr_subtitle_asr_settings_read(db,&asr,e)) return false;
    bool okay=vr_json_parse(asr,strlen(asr),ASR_MAX,&in,e) && vr_json_parse("{}",2,ASR_MAX,&out,e);
    free(asr);
    if (!okay) goto done;
    static const char *const projected[]={"openvino_device","openvino_num_beams","openvino_max_new_tokens",
        "openvino_vad_enabled","openvino_vad_threshold","external_whisper_base_url","external_whisper_model",
        "external_whisper_api_key_set","external_whisper_batch_size","external_whisper_vad_enabled",
        "external_whisper_vad_threshold","external_whisper_min_silence_ms","external_whisper_speech_pad_ms",
        "external_whisper_condition_on_previous_text","external_whisper_max_segment_seconds",
        "external_whisper_max_segment_chars","groq_whisper_model","groq_whisper_api_key_set",
        "cloudflare_workers_ai_account_id","cloudflare_workers_ai_model","cloudflare_workers_ai_api_key_set"};
    vr_json_value root=vr_json_root_value(in);
    okay=vr_json_object_copy_value(out,"asr_engine",in,field(in,root,"default_engine"),e);
    for (size_t i=0;okay && i<sizeof(projected)/sizeof(*projected);i++)
        okay=vr_json_object_copy_value(out,projected[i],in,field(in,root,projected[i]),e);
    static const struct {const char *field,*var,*fallback;} envs[]={
        {"whisper_model","SUBTITLE_WHISPER_MODEL","tiny"},
        {"whisper_model_dir","SUBTITLE_WHISPER_MODEL_DIR","/models/whisper"},
        {"whisper_device","SUBTITLE_WHISPER_DEVICE","cpu"},
        {"whisper_compute_type","SUBTITLE_WHISPER_COMPUTE_TYPE","int8"},
        {"openvino_model","SUBTITLE_OPENVINO_MODEL",""}
    };
    for (size_t i=0;okay && i<sizeof(envs)/sizeof(*envs);i++) {
        const char *s=env(envs[i].var,envs[i].fallback);
        okay=vr_json_object_set_string(out,envs[i].field,s,strlen(s),e);
    }
    int64_t threads=env_i("SUBTITLE_WHISPER_CPU_THREADS",0),workers=env_i("SUBTITLE_WHISPER_NUM_WORKERS",1);
    if (threads<0) threads=0;
    if (workers<1) workers=1;
    bool cuda=regular_file(env("VIDEOROLL_V2_CUDA_ASR_PYTHON","/DATA/videoroll-cuda-asr/venv/bin/python")) &&
              regular_file(vr_asr_cuda_bridge());
    size_t bytes;
    okay=okay && vr_json_object_set_i64(out,"whisper_cpu_threads",threads,e) &&
        vr_json_object_set_i64(out,"whisper_num_workers",workers,e) &&
        vr_json_object_set_i64(out,"whisper_cpu_threads_effective",threads?threads:effective_cpu_threads(),e) &&
        vr_json_object_set_i64(out,"whisper_num_workers_effective",workers,e) &&
        vr_json_object_set_bool(out,"faster_whisper_installed",false,e) &&
        vr_json_object_set_bool(out,"openvino_installed",vr_asr_openvino_installed(),e) &&
        vr_json_object_set_bool(out,"cuda_asr_installed",cuda,e) &&
        vr_json_write(out,response,&bytes,e);
done:
    vr_json_document_free(in);vr_json_document_free(out);return okay;
}

/* Patch keys are sorted by decoded UTF-8 bytes; Rust serde_json::Map uses
 * sorted keys and duplicate-last Value semantics. Bound entry enumeration
 * before any database change (the adapter's entry_at is indexed). */
typedef struct {text key;vr_json_value value;size_t index;} entry;
static int compare_entry(const void *a,const void *b) {
    const entry *x=a,*y=b;
    size_t n=x->key.n<y->key.n?x->key.n:y->key.n;
    int order=memcmp(x->key.s,y->key.s,n);
    if (order) return order;
    if (x->key.n!=y->key.n) return x->key.n<y->key.n?-1:1;
    return x->index<y->index?-1:x->index>y->index?1:0;
}
static bool same_key(text a,text b) {return a.n==b.n && !memcmp(a.s,b.s,a.n);}
static bool remove_key(vr_json_document *doc,const char *k,vr_error *e) {
    return !vr_json_object_has(doc,k) || vr_json_object_remove(doc,k,e);
}
static bool trim_value(const vr_json_document *doc,vr_json_value val,text *t) {
    size_t start,n;
    if (!vr_json_value_is_string(doc,val,&t->s,&t->n) ||
        !vr_management_trim_unicode_space(t->s,t->n,&start,&n)) return false;
    t->s+=start;t->n=n;return true;
}
static bool set_text(vr_json_document *doc,const char *key,text t,vr_error *e) {
    return t.n?vr_json_object_set_string(doc,key,t.s,t.n,e):remove_key(doc,key,e);
}
static bool set_secret(vr_json_document *doc,const char *key,text t,vr_error *e) {
    if (!t.n) return remove_key(doc,key,e);
    /* Original ASR writes use the existing dbplain:v1 compatibility envelope;
     * preserve exact format, wipe temporary bytes, never decrypt or return it. */
    const char prefix[]="dbplain:v1:";
    size_t n=sizeof(prefix)-1+t.n;
    char *encoded=malloc(n+1);
    if (!encoded) return false;
    memcpy(encoded,prefix,sizeof(prefix)-1);
    memcpy(encoded+sizeof(prefix)-1,t.s,t.n);encoded[n]='\0';
    bool okay=vr_json_object_set_string(doc,key,encoded,n,e);
    vr_secret_compat_free(encoded,n);return okay;
}
typedef enum {ASR_TEXT,ASR_ENGINE,ASR_CUDA_PRECISION,ASR_PROMPT,ASR_BOOL,ASR_NUM,
    ASR_SECRET,ASR_URL,ASR_GROQ_MODEL} patch_kind;
typedef struct {const char *key;const char *sub;int nested;patch_kind kind;
    double lo,hi;bool int_required;bool cuda_int;} patch_field;
/* nested: 0 root, 1 external, 2 groq, 3 cloud. Preserve original int checks
 * in validate_number separately from CUDA's subsequent integer checks. */
#define ROOT(k,kind) {k,k,0,kind,0,0,false,false}
#define NROOT(k,lo,hi,i,c) {k,k,0,ASR_NUM,lo,hi,i,c}
#define EXT(k,kind) {"external_whisper_" k,k,1,kind,0,0,false,false}
#define EN(k,lo,hi,i) {"external_whisper_" k,k,1,ASR_NUM,lo,hi,i,false}
static const patch_field fields[]={
    ROOT("default_engine",ASR_ENGINE),ROOT("cuda_compute_type",ASR_CUDA_PRECISION),
    NROOT("cuda_device_index",0,0,true,true),NROOT("cuda_num_beams",1,8,true,true),
    NROOT("cuda_batch_size",1,8,true,true),NROOT("cuda_vad_min_silence_ms",50,5000,true,true),
    NROOT("cuda_vad_speech_pad_ms",0,2000,true,true),NROOT("cuda_vad_min_speech_ms",0,1000,true,true),
    NROOT("cuda_language_detection_segments",1,10,true,true),NROOT("cuda_retry_beam_size",2,5,true,true),
    NROOT("cuda_no_repeat_ngram_size",0,10,true,true),NROOT("cuda_idle_unload_seconds",0,300,false,true),
    ROOT("cuda_auto_batch",ASR_BOOL),ROOT("cuda_vad_enabled",ASR_BOOL),
    ROOT("cuda_retry_low_confidence",ASR_BOOL),ROOT("cuda_batch_checkpoint_enabled",ASR_BOOL),
    ROOT("cuda_multilingual",ASR_BOOL),ROOT("cuda_encoder_retry_enabled",ASR_BOOL),
    NROOT("cuda_vad_threshold",.1,.95,false,false),NROOT("cuda_language_detection_threshold",.1,.99,false,false),
    NROOT("cuda_hallucination_silence_threshold",.5,5.,false,false),NROOT("cuda_repetition_penalty",1.,1.5,false,false),
    ROOT("cuda_hotwords",ASR_PROMPT),ROOT("cuda_initial_prompt",ASR_PROMPT),
    ROOT("default_language",ASR_TEXT),ROOT("default_model",ASR_TEXT),ROOT("openvino_device",ASR_TEXT),
    ROOT("model_download_proxy",ASR_TEXT),ROOT("openvino_vad_enabled",ASR_BOOL),
    NROOT("openvino_num_beams",1,16,true,false),NROOT("openvino_max_new_tokens",1,4096,true,false),
    NROOT("openvino_vad_threshold",.1,.95,false,false),
    EXT("base_url",ASR_URL),EXT("model",ASR_TEXT),
    {"external_whisper_api_key","api_key_enc",1,ASR_SECRET,0,0,false,false},
    EN("batch_size",1,32,true),EN("max_concurrency",1,8,true),EXT("vad_enabled",ASR_BOOL),
    EN("vad_threshold",.1,.95,false),EN("min_silence_ms",50,5000,true),
    EN("speech_pad_ms",0,2000,true),EXT("condition_on_previous_text",ASR_BOOL),
    EN("max_segment_seconds",1,30,false),EN("max_segment_chars",10,500,true),
    {"groq_whisper_model","model",2,ASR_GROQ_MODEL,0,0,false,false},
    {"groq_whisper_api_key","api_key_enc",2,ASR_SECRET,0,0,false,false},
    {"cloudflare_workers_ai_account_id","account_id",3,ASR_TEXT,0,0,false,false},
    {"cloudflare_workers_ai_model","model",3,ASR_TEXT,0,0,false,false},
    {"cloudflare_workers_ai_api_key","api_key_enc",3,ASR_SECRET,0,0,false,false}
};
#undef ROOT
#undef NROOT
#undef EXT
#undef EN
static const patch_field *find(text key) {
    for (size_t i=0;i<sizeof(fields)/sizeof(*fields);i++) if (eq(key,fields[i].key)) return &fields[i];
    return NULL;
}
/* Returns original typed validation errors; a NULL error detail means OOM /
 * infrastructure. Do not report caller-controlled key or secret content. */
static bool apply(vr_json_document *dest,const vr_json_document *body,
                  const patch_field *f,vr_json_value val,const char **detail,vr_error *e) {
    text t;bool b;double n;int64_t i;
    const char *key=f->key;
    switch (f->kind) {
    case ASR_BOOL:
        if (!vr_json_value_is_bool(body,val,&b)) {
            *detail=strncmp(key,"cuda_",5)==0?"invalid input: CUDA boolean required":"invalid input: ASR boolean required";
            return false;
        }
        return vr_json_object_set_bool(dest,f->sub,b,e);
    case ASR_NUM:
        if (!vr_json_value_number(body,val,&n)) {*detail="invalid input: ASR number required";return false;}
        if (!isfinite(n) || n<f->lo || n>f->hi) {*detail="invalid input: ASR numeric field out of supported range";return false;}
        if (f->int_required && !vr_json_value_i64(body,val,&i)) {*detail="invalid input: ASR integer required";return false;}
        if (f->cuda_int) {
            if (!vr_json_value_i64(body,val,&i)) {*detail="invalid input: CUDA integer required";return false;}
            if ((!strcmp(key,"cuda_batch_size") && i!=1 && i!=2 && i!=4 && i!=8) ||
                (!strcmp(key,"cuda_idle_unload_seconds") && i!=0 && i<15)) {
                *detail="invalid input: CUDA integer outside supported range";return false;
            }
        }
        return vr_json_object_copy_value(dest,f->sub,body,val,e);
    case ASR_CUDA_PRECISION:
        if (!vr_json_value_is_string(body,val,&t.s,&t.n) || (!eq(t,"float16") && !eq(t,"int8_float16"))) {
            *detail="invalid input: invalid CUDA precision";return false;
        }
        return set_text(dest,f->sub,t,e);
    case ASR_GROQ_MODEL:
        if (!vr_json_value_is_string(body,val,&t.s,&t.n) ||
            (t.n && !eq(t,"whisper-large-v3") && !eq(t,"whisper-large-v3-turbo"))) {
            *detail="invalid input: unsupported Groq whisper model";return false;
        }
        return set_text(dest,f->sub,t,e);
    default:
        if (!trim_value(body,val,&t)) {
            *detail=f->kind==ASR_SECRET?"invalid input: API key must be a string":
                f->kind==ASR_PROMPT?"invalid input: CUDA prompt must be text":
                f->kind==ASR_ENGINE?"invalid input: ASR engine must be string":
                f->nested?"invalid input: ASR field must be string":"invalid input: ASR text required";
            return false;
        }
        if (f->kind==ASR_ENGINE && t.n) {
            static const char *const engines[]={"mock","openvino","cuda-whisper","auto-local","external-whisper","groq-whisper","cloudflare-workers-ai"};
            bool valid=false;
            for (size_t j=0;j<sizeof(engines)/sizeof(*engines);j++) if (eq(t,engines[j])) valid=true;
            if (!valid) {*detail="invalid input: ASR engine is unsupported";return false;}
        }
        if (f->kind==ASR_PROMPT && limit(t,!strcmp(key,"cuda_hotwords")?500:1000)<t.n) {
            *detail="invalid input: CUDA prompt exceeds limit";return false;
        }
        if (!strcmp(key,"model_download_proxy") && limit(t,2048)<t.n) {
            *detail="invalid input: model download proxy too long";return false;
        }
        if (f->kind==ASR_SECRET) {
            if (limit(t,4096)<t.n) {*detail="invalid input: ASR API key exceeds limit";return false;}
            return set_secret(dest,f->sub,t,e);
        }
        if (f->kind==ASR_URL && t.n) {
            size_t len;char *url=normalize_url(t,&len);
            if (!url) return false;
            bool okay=vr_json_object_set_string(dest,f->sub,url,len,e);
            free(url);return okay;
        }
        return set_text(dest,f->sub,t,e);
    }
}
static bool load_object(const vr_json_document *src,vr_json_value value,
                        vr_json_document **out,vr_error *e) {
    if (!vr_json_value_is_object(src,value)) return vr_json_parse("{}",2,ASR_MAX,out,e);
    char *buffer=NULL;size_t n=0;
    if (!vr_json_value_write(src,value,ASR_MAX,&buffer,&n,e)) return false;
    bool okay=vr_json_parse(buffer,n,ASR_MAX,out,e);
    vr_secret_compat_free(buffer,n);return okay;
}
int vr_subtitle_asr_settings_write(vr_db_pool *db,const char *body,size_t length,
                                   char **response,const char **detail,vr_error *e) {
    static const char *const names[]={NULL,"external_whisper","groq_whisper","cloudflare_workers_ai"};
    vr_json_document *input=NULL,*original=NULL,*stored[4]={NULL},*snapshot=NULL,*out=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *res=NULL;
    entry *keys=NULL;char *buffer=NULL;size_t bytes=0;
    *response=NULL;*detail=NULL;
    int code=500;
    /* Axum JSON extractor precedes gate. */
    if (!vr_json_parse(body,length,ASR_MAX,&input,e)) {code=400;*detail="invalid JSON body";goto done;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if (!gate || (strcmp(gate,"true") && strcmp(gate,"1"))) {
        code=409;*detail="conflict: V1 subtitle settings write disabled";goto done;
    }
    vr_json_value root=vr_json_root_value(input);
    if (!vr_json_value_is_object(input,root)) {code=400;*detail="invalid input: ASR settings must be object";goto done;}
    size_t count=vr_json_value_size(input,root);
    if (count>2048) {code=400;*detail="ASR settings contain too many fields";goto done;}
    keys=calloc(count?count:1,sizeof(*keys));if (!keys) goto done;
    for (size_t j=0;j<count;j++) {
        keys[j].index=j;
        if (!vr_json_object_entry_at(input,root,j,&keys[j].key.s,&keys[j].key.n,&keys[j].value)) goto done;
    }
    qsort(keys,count,sizeof(*keys),compare_entry);
    if (!vr_db_transaction_begin(db,&tx,e) ||
        !vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='subtitle.asr' FOR UPDATE",
                                 0,NULL,&res,e)) goto done;
    if (vr_db_result_rows(res)) {
        size_t n;const char *s=vr_db_result_value(res,0,0,&n);
        if (!s || !vr_json_parse(s,n,ASR_MAX,&original,e)) goto done;
    } else if (!vr_json_parse("{}",2,ASR_MAX,&original,e)) goto done;
    vr_db_result_free(res);res=NULL;
    if (!load_object(original,vr_json_root_value(original),&stored[0],e)) goto done;
    for (size_t j=0;j<count;j++) {
        if (j+1<count && same_key(keys[j].key,keys[j+1].key)) continue;
        if (vr_json_value_is_null(input,keys[j].value)) continue;
        const patch_field *f=find(keys[j].key);
        if (!f) {code=400;*detail="invalid input: unknown ASR settings field";goto done;}
        if (f->nested && !stored[f->nested] &&
            !load_object(original,field(original,vr_json_root_value(original),names[f->nested]),&stored[f->nested],e)) goto done;
        if (!apply(stored[f->nested],input,f,keys[j].value,detail,e)) {
            if (*detail) code=400;
            goto done;
        }
    }
    for (size_t j=1;j<4;j++) if (stored[j]) {
        vr_json_document *nested=NULL;
        if (!vr_json_write(stored[j],&buffer,&bytes,e)) goto done;
        bool okay=vr_json_parse(buffer,bytes,ASR_MAX,&nested,e) &&
            vr_json_object_copy_value(stored[0],names[j],nested,vr_json_root_value(nested),e);
        vr_json_document_free(nested);vr_secret_compat_free(buffer,bytes);buffer=NULL;bytes=0;
        if (!okay) goto done;
    }
    if (!vr_json_write(stored[0],&buffer,&bytes,e) ||
        !vr_json_parse(buffer,bytes,ASR_MAX,&snapshot,e) ||
        !vr_json_parse("{}",2,ASR_MAX,&out,e) || !vr_subtitle_asr_project(out,snapshot,false,e)) goto done;
    /* Allocate public output before committing so failed formatting cannot
     * accidentally leave a mutation behind. Exactly original version=2. */
    size_t response_length;
    if (!vr_json_write(out,response,&response_length,e) ||
        !vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.asr',$1::jsonb,2)"
                                 " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=2,updated_at=now()",
                                 1,(const char *const[]){buffer},&res,e)) goto done;
    vr_db_result_free(res);res=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if (committed) code=200;
done:
    vr_db_result_free(res);
    if (tx) vr_db_transaction_rollback(tx);
    vr_json_document_free(input);vr_json_document_free(original);
    for (size_t j=0;j<4;j++) vr_json_document_free(stored[j]);
    vr_json_document_free(snapshot);vr_json_document_free(out);
    vr_secret_compat_free(buffer,bytes);free(keys);
    if (code!=200) {free(*response);*response=NULL;}
    if (!*detail) *detail="internal server error";
    return code;
}

/* Read settings once so the configured endpoint and its key cannot come
 * from different versions. Release the DB result before provider I/O. */
int vr_asr_diagnostic_run(vr_db_pool *db, vr_asr_test_kind kind, const char *body, size_t length,
                          const atomic_bool *cancel, char **response, bool *plain) {
    bool qualified=false;
    int status=vr_subtitle_asr_test_qualify(kind,body,length,cancel,response,plain,&qualified);
    if (status!=501 || !qualified) return status;
    free(*response);
    *response=NULL;
    vr_error e={0};
    vr_db_result *res=NULL;
    vr_json_document *raw=NULL,*out=NULL;
    yyjson_doc *stored=NULL,*projected=NULL;
    char *public_json=NULL;
    size_t n=0, bytes=0;
    status=500;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.asr'),'{}'::jsonb)::text",
                            0,NULL,&res,&e)) goto done;
    const char *s=vr_db_result_value(res,0,0,&n);
    if (!s || n>ASR_MAX || !(stored=yyjson_read(s,n,0))) goto done;
    if (kind==VR_ASR_TEST_EXTERNAL) {
        if (!vr_asr_stored_json_parse(s,n,ASR_MAX,&raw,&e) || !vr_json_parse("{}",2,ASR_MAX,&out,&e) ||
            !vr_subtitle_asr_project(out,raw,true,&e) || !vr_json_write(out,&public_json,&bytes,&e) ||
            !(projected=yyjson_read(public_json,bytes,0))) goto done;
    }
    vr_db_result_free(res);
    res=NULL;
    const char *key=kind==VR_ASR_TEST_EXTERNAL ? "SUBTITLE_EXTERNAL_WHISPER_API_KEY" :
        kind==VR_ASR_TEST_GROQ ? "SUBTITLE_GROQ_WHISPER_API_KEY" : "SUBTITLE_CLOUDFLARE_API_KEY";
    const char *override=kind==VR_ASR_TEST_EXTERNAL ? NULL :
        getenv(kind==VR_ASR_TEST_GROQ ? "VIDEOROLL_V2_TEST_GROQ_BASE" : "VIDEOROLL_V2_TEST_CLOUDFLARE_BASE");
    status=vr_subtitle_asr_execute_snapshot(kind,body,length,yyjson_doc_get_root(stored),
        projected ? yyjson_doc_get_root(projected) : NULL,getenv(key),override,cancel,response,plain);
done:
    vr_db_result_free(res);
    vr_json_document_free(raw);
    vr_json_document_free(out);
    yyjson_doc_free(stored);
    yyjson_doc_free(projected);
    free(public_json);
    return status;
}
