#define _GNU_SOURCE
#include "videoroll/dubbing_status.h"
#include "videoroll/index_echo_status.h"
#include "videoroll/json.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CONFIG_LIMIT (256U * 1024U)
#define RESIDENT_LIMIT (64U * 1024U)

static bool cancelled(const atomic_bool *flag) { return flag && atomic_load(flag); }
static const char *env_default(const char *key, const char *otherwise) {
    const char *value=getenv(key); return value ? value : otherwise;
}
static bool env_is(const char *key, const char *expected) {
    const char *value=getenv(key); return value && strcmp(value,expected)==0;
}
static char *join(const char *base, const char *child) {
    char *path=NULL;
    if (asprintf(&path,"%s%s%s",base,*base?"/":"",child)<0) return NULL;
    return path;
}
static bool regular(const char *path, bool large) {
    struct stat st;
    return path && stat(path,&st)==0 && (large ? st.st_size>1000000000LL : S_ISREG(st.st_mode));
}
static bool has(const char *base, const char *child, bool large) {
    char *path=join(base,child);
    bool result=regular(path,large); free(path); return result;
}
static bool common_ready(const vr_config *config,const char *runtime) {
    const char *python=config->youdub_python ? config->youdub_python : getenv("VIDEOROLL_YOUDUB_PYTHON");
    char *path=python?NULL:join(runtime,"venv/bin/python");
    bool ready=has(runtime,"backend/app/pipeline.py",false) &&
        has(runtime,"submodule/demucs/demucs/api.py",false) && regular(python?python:path,false);
    free(path); return ready;
}
static bool vox_ready(const char *runtime, bool common) {
    const char *model=getenv("VOXCPM_MODEL_DIR");
    char *path=model?NULL:join(runtime,"models/OpenBMB__VoxCPM2-modelscope");
    bool ready=common && (model||path) && has(model?model:path,"model.safetensors",true) &&
        has(model?model:path,"audiovae.pth",false);
    free(path); return ready;
}
static bool moss_ready(bool common) {
    const char *model=env_default("MOSS_TTS_MODEL_DIR","/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5");
    const char *codec=env_default("MOSS_TTS_CODEC_DIR","/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer");
    if (!common || !has(model,"config.json",false) || !has(model,"chat_template.jinja",false) ||
        !has(model,"model.safetensors.index.json",false) ||
        !has(codec,"config.json",false) || !has(codec,"model.safetensors.index.json",false)) return false;
    char name[64];
    for (int i=1;i<=4;++i) {
        (void)snprintf(name,sizeof(name),"model-%05d-of-00004.safetensors",i);
        if (!has(model,name,true)) return false;
    }
    for (int i=1;i<=2;++i) {
        (void)snprintf(name,sizeof(name),"model-%05d-of-00002.safetensors",i);
        if (!has(codec,name,true)) return false;
    }
    return true;
}
/* Read-only installation metadata predicate, shared with manual admission.
 * Does not probe resident sockets or execute a Python/model process. */
bool vr_dubbing_moss_installed(const vr_config *config,const char *runtime) {
    return config && runtime && moss_ready(common_ready(config,runtime));
}

/* serde_json object parsing retains the last repeated key. Canonical JSON
 * normalizes that behavior before reading the trusted local status fields. */
static vr_json_document *parse_status(const char *bytes,size_t n,size_t cap) {
    vr_json_document *raw=NULL,*doc=NULL;
    vr_error error;
    char *canonical=NULL;
    size_t length=0U;
    if (vr_json_parse(bytes,n,cap,&raw,&error) &&
        vr_json_write_canonical(raw,cap*4U,&canonical,&length,&error))
        (void)vr_json_parse(canonical,length,cap*4U,&doc,&error);
    free(canonical); vr_json_document_free(raw); return doc;
}
/* Limit reads to a regular file; never block on an unexpected FIFO/device.
 * Oversized or malformed configuration is treated as unavailable. */
static vr_json_document *read_control(const char *runtime,const atomic_bool *flag,bool *bounded_failure) {
    char *path=join(runtime,"videoroll-control.json");
    if (!path) return NULL;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK); free(path);
    if (fd<0) return NULL;
    struct stat st;
    unsigned char *data=NULL;
    vr_json_document *doc=NULL;
    if (fstat(fd,&st)!=0) goto done;
    if (!S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>CONFIG_LIMIT ||
        !(data=malloc(CONFIG_LIMIT+1U))) {
        *bounded_failure=true; goto done;
    }
    size_t n=0;
    while (!cancelled(flag)) {
        ssize_t got=read(fd,data+n,CONFIG_LIMIT+1U-n);
        if (got<0 && errno==EINTR) continue;
        if (got<0) break;
        if (got==0) { doc=parse_status((const char*)data,n,CONFIG_LIMIT); break; }
        n+=(size_t)got;
        if (n>CONFIG_LIMIT) { *bounded_failure=true; break; }
    }
done:
    free(data); close(fd); return doc;
}
static int64_t monotonic_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)!=0) return -1;
    return t.tv_sec*1000LL+t.tv_nsec/1000000LL;
}
static bool wait_fd(int fd,short events,int64_t deadline,const atomic_bool *flag) {
    struct pollfd p={.fd=fd,.events=events};
    while (!cancelled(flag)) {
        int64_t now=monotonic_ms();
        if (now<0 || now>=deadline) break;
        int wait=(int)(deadline-now);
        if (wait>20) wait=20;
        int got=poll(&p,1,wait);
        if (got>0) return (p.revents&(events|POLLHUP|POLLERR))!=0;
        if (got<0 && errno!=EINTR) break;
    }
    return false;
}
/* Rust performs exactly one read-only newline-terminated ping. No resident
 * start/stop/release, no GPU probing. One 400ms monotonic deadline and 64KiB
 * defensive reply bound. The returned document owns its provider string. */
static vr_json_document *ping(const char *runtime,const atomic_bool *flag) {
    char *path=join(runtime,"voxcpm-resident.sock");
    if (!path) return NULL;
    struct sockaddr_un address={.sun_family=AF_UNIX};
    if (strlen(path)>=sizeof(address.sun_path)) { free(path); return NULL; }
    strcpy(address.sun_path,path); free(path);
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return NULL;
    vr_json_document *doc=NULL;
    char *buf=NULL;
    int64_t deadline=monotonic_ms()+400;
    if (connect(fd,(struct sockaddr*)&address,sizeof(address))!=0) {
        if (errno!=EINPROGRESS && errno!=EAGAIN) goto done;
        int err=0; socklen_t len=sizeof(err);
        if (!wait_fd(fd,POLLOUT,deadline,flag) ||
            getsockopt(fd,SOL_SOCKET,SO_ERROR,&err,&len)!=0 || err) goto done;
    }
    static const char command[]="{\"command\":\"ping\"}\n";
    size_t sent=0;
    while (sent<sizeof(command)-1U && wait_fd(fd,POLLOUT,deadline,flag)) {
        ssize_t n=send(fd,command+sent,sizeof(command)-1U-sent,MSG_NOSIGNAL);
        if (n>0) sent+=(size_t)n;
        else if (n==0 || (errno!=EAGAIN && errno!=EINTR)) goto done;
    }
    if (sent!=sizeof(command)-1U || !(buf=malloc(RESIDENT_LIMIT))) goto done;
    size_t n=0;
    while (n<RESIDENT_LIMIT && wait_fd(fd,POLLIN,deadline,flag)) {
        ssize_t count=recv(fd,buf+n,RESIDENT_LIMIT-n,0);
        if (count<0 && (errno==EAGAIN||errno==EINTR)) continue;
        if (count<0) break;
        if (count==0) {
            doc=parse_status(buf,n,RESIDENT_LIMIT); break;
        }
        char *newline=memchr(buf+n,'\n',(size_t)count);
        n+=(size_t)count;
        if (newline) { doc=parse_status(buf,(size_t)(newline-buf)+1U,RESIDENT_LIMIT); break; }
    }
done:
    free(buf); close(fd); return doc;
}
static bool active_jobs(vr_db_pool *db,const atomic_bool *flag,int64_t *active,vr_error *e) {
    static const char sql[] =
      "SELECT (SELECT count(*) FROM dubbing_jobs WHERE request_json->>'model_path' IN "
      "('youdub:voxcpm2','youdub:moss-tts') AND status IN('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')) + "
      "(SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND "
      "(j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR "
      "(w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('pending','running','processing'))))";
    vr_db_transaction *tx=NULL;
    vr_db_result *result=NULL;
    bool okay=false;
    if (cancelled(flag) || !vr_db_transaction_begin(db,&tx,e) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&result,e)) goto done;
    vr_db_result_free(result); result=NULL;
    if (cancelled(flag) || !vr_db_transaction_query(tx,sql,0,NULL,&result,e) ||
        vr_db_result_rows(result)!=1U) goto done;
    const char *v=vr_db_result_value(result,0,0,NULL);
    char *end=NULL;
    if (!v) goto done;
    errno=0; long long x=strtoll(v,&end,10);
    if (errno || end==v || *end || x<0) goto done;
    *active=x; okay=!cancelled(flag);
done:
    vr_db_result_free(result); if (tx) vr_db_transaction_rollback(tx);
    return okay;
}
/* A successful poll, not a configured slot or queued job, proves readiness.
 * Prefer a live poller over stale/crashed peers, then the newest evidence. */
static bool worker_summary(vr_db_pool *db,bool configured,bool paused,
                           vr_json_document **wrapper,vr_error *error) {
    static const char sql[]=
        "WITH evidence AS (SELECT value_json v,updated_at,CASE"
        " WHEN value_json->>'state'='not_started' THEN 'not_started'"
        " WHEN updated_at NOT BETWEEN now()-interval '15 seconds' AND now() THEN 'heartbeat_timeout'"
        " WHEN value_json->>'state' IN ('running','fault') THEN value_json->>'state'"
        " WHEN value_json->>'state' IN ('idle','busy') AND value_json->>'last_successful_poll_at' IS NOT NULL"
        " AND value_json->>'last_heartbeat_at' IS NOT NULL THEN CASE WHEN $1::boolean THEN 'paused'"
        " ELSE value_json->>'state' END ELSE 'unknown' END AS state FROM app_settings"
        " WHERE key LIKE 'runtime:dubbing:%' AND key='runtime:dubbing:'||(value_json->>'worker_id')"
        " AND value_json->>'role'='dubbing-worker')"
        " SELECT jsonb_build_object('worker',v||jsonb_build_object('state',state,'available',state IN ('idle','busy')))::text"
        " FROM evidence ORDER BY (state IN ('idle','busy','paused')) DESC,updated_at DESC LIMIT 1";
    vr_db_result *r=NULL;
    const char *shape="{\"worker\":{\"state\":\"unknown\",\"available\":false}}";
    vr_error probe={0};
    if (!configured) shape="{\"worker\":{\"state\":\"unconfigured\",\"available\":false}}";
    else if (vr_db_query_params(db,sql,1,(const char *[]){paused?"true":"false"},&r,&probe))
        shape=vr_db_result_rows(r)?vr_db_result_value(r,0,0,NULL):
            "{\"worker\":{\"state\":\"not_started\",\"available\":false}}";
    bool ok=shape && vr_json_parse(shape,strlen(shape),strlen(shape),wrapper,error);
    vr_db_result_free(r);
    return ok;
}
static bool truth(const vr_json_document *doc,const char *key,bool fallback) {
    bool value; return doc && vr_json_object_bool(doc,key,&value)?value:fallback;
}
static uint64_t bounded(const vr_json_document *doc,const char *key,uint64_t min,uint64_t max,uint64_t fallback) {
    uint64_t value; return doc && vr_json_object_u64(doc,key,&value) && value>=min && value<=max?value:fallback;
}
static bool same(const char *a,size_t n,const char *b) { return a && strlen(b)==n && !memcmp(a,b,n); }

unsigned int vr_dubbing_status(const vr_config *config,vr_db_pool *db,bool summary,
                                const atomic_bool *flag,char **body) {
    *body=NULL;
    if (env_is("VIDEOROLL_V2_DUBBING_BACKEND","index-echo")) {
        vr_json_document *out=NULL,*native=NULL,*wrapper=NULL;
        vr_error error;size_t length=0;
        bool okay=vr_index_echo_status(db,flag,&out,&error);
        if (okay && summary) {
            char *json=NULL;
            okay=vr_json_write(out,&json,&length,&error)&&
                vr_json_parse(json,length,length,&native,&error)&&
                worker_summary(db,false,false,&wrapper,&error)&&
                vr_json_object_copy_value(wrapper,"native",native,vr_json_root_value(native),&error);
            free(json);
        }
        if(okay)okay=vr_json_write(summary?wrapper:out,body,&length,&error);
        vr_json_document_free(wrapper);vr_json_document_free(native);vr_json_document_free(out);
        return okay?200U:500U;
    }
    const char *runtime=config->youdub_runtime?config->youdub_runtime:
        env_default("VIDEOROLL_YOUDUB_RUNTIME","/DATA/youdub-runtime");
    bool bounded_failure=false;
    vr_json_document *control=read_control(runtime,flag,&bounded_failure), *resident_doc=NULL,*out=NULL,*wrapper=NULL,*native=NULL;
    if (bounded_failure) { vr_json_document_free(control); return 500U; }
    vr_error error; size_t length=0;
    const char *provider="voxcpm2",*resident_provider=NULL;
    size_t provider_len=7,resident_len=0;
    if (control) (void)vr_json_object_string(control,"tts_provider",&provider,&provider_len);
    if (!provider) { provider="voxcpm2"; provider_len=7; }
    bool moss=same(provider,provider_len,"moss-tts"), vox=same(provider,provider_len,"voxcpm2");
    const bool common=common_ready(config,runtime), moss_installed=moss_ready(common);
    const bool ready=moss?moss_installed:vox&&vox_ready(runtime,common);
    const bool enabled=truth(control,"enabled",false), resident=enabled&&truth(control,"resident",false);
    int64_t active;
    if (!active_jobs(db,flag,&active,&error)) goto done;
    bool gpu=false,idle=false;
    if (resident && active==0 && !cancelled(flag)) {
        resident_doc=ping(runtime,flag);
        if (resident_doc) {
            vr_json_value result=vr_json_object_get_value(resident_doc,vr_json_root_value(resident_doc),"result");
            (void)vr_json_value_is_string(resident_doc,vr_json_object_get_value(resident_doc,result,"provider"),&resident_provider,&resident_len);
            (void)vr_json_value_is_bool(resident_doc,vr_json_object_get_value(resident_doc,result,"gpu_loaded"),&gpu);
            (void)vr_json_value_is_bool(resident_doc,vr_json_object_get_value(resident_doc,result,"idle_released"),&idle);
        }
    }
    bool matching=resident_provider && resident_len==provider_len && !memcmp(provider,resident_provider,provider_len);
    bool loaded=gpu&&matching, idle_released=idle&&!gpu&&matching;
    const char *message;
    char mismatch[180];
    if (moss) message=loaded?"MOSS 8B 已驻留在 GPU，连续任务复用模型":idle_released?
        "MOSS 8B 空闲显存已释放；CPU 参考缓存保留，下次任务自动加载":resident?
        "MOSS 8B 正在加载；请等待显存状态更新":ready&&enabled?
        "MOSS 8B 已就绪，按任务加载并在任务结束后释放显存":ready?
        "MOSS 8B 已停止接受新配音任务":"MOSS 8B 模型、Audio Tokenizer 或 YouDub 运行环境尚未安装";
    else message=loaded?"模型已驻留在 GPU，连续任务复用模型":resident?
        "驻留进程正在加载模型；请等待显存状态更新":ready&&enabled?
        "模型按任务加载，结束后释放显存":ready?"已停止接受新配音任务":"YouDub VoxCPM2 模型或运行环境尚未安装";
    if (resident && active==0 && gpu && !matching) {
        const char *actual=same(resident_provider,resident_len,"moss-tts")?"MOSS 8B":
            same(resident_provider,resident_len,"voxcpm2")?"VoxCPM2":"未知模型";
        (void)snprintf(mismatch,sizeof(mismatch),"当前驻留进程加载的是 %s，需要切换到 %s",actual,moss?"MOSS 8B":"VoxCPM2");
        message=mismatch;
    }
    if (cancelled(flag) || !vr_json_parse("{}",2,2,&out,&error)) goto done;
#define B(k,v) vr_json_object_set_bool(out,k,v,&error)
#define S(k,v) vr_json_object_set_string(out,k,v,strlen(v),&error)
#define N(k,v) vr_json_object_set_u64(out,k,v,&error)
    if (!(S("engine",moss?"youdub:moss-tts":"youdub:voxcpm2")&&B("installed",ready)&&B("enabled",enabled)&&
          B("resident",resident)&&B("accepting_jobs",ready&&enabled)&&N("active_jobs",(uint64_t)active)&&
          B("busy",active>0)&&S("mode",resident?"resident":"on_demand")&&
          (active>0?vr_json_object_set_null(out,"gpu_loaded",&error):B("gpu_loaded",loaded))&&S("message",message)&&
          (resident_provider?vr_json_object_set_string(out,"resident_provider",resident_provider,resident_len,&error):
           vr_json_object_set_null(out,"resident_provider",&error))&&B("resident_idle_released",idle_released)&&
          N("moss_idle_seconds",bounded(control,"moss_idle_seconds",15,600,60))&&
          vr_json_object_set_string(out,"tts_provider",provider,provider_len,&error)&&
          S("model",moss?"MOSS-TTS-v1.5 8B":"VoxCPM2")&&
          B("parallel_phases",env_is("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL","1"))&&
          B("tts_auto_batch",truth(control,"tts_auto_batch",true))&&N("tts_batch_size",bounded(control,"tts_batch_size",1,32,32))&&
          B("moss_auto_batch",truth(control,"moss_auto_batch",true))&&N("moss_batch_size",bounded(control,"moss_batch_size",1,32,16))&&
          B("moss_installed",moss_installed))) goto done;
#undef B
#undef S
#undef N
    if (summary) {
        char *native_body=NULL;
        bool parsed=vr_json_write(out,&native_body,&length,&error) &&
            vr_json_parse(native_body,length,length,&native,&error);
        free(native_body);
        if (!parsed || !worker_summary(db,config->youdub_runtime && *config->youdub_runtime,
                                       control && !enabled,&wrapper,&error) ||
            !vr_json_object_copy_value(wrapper,"native",native,vr_json_root_value(native),&error)) goto done;
    }
    (void)vr_json_write(summary?wrapper:out,body,&length,&error);
done:
    vr_json_document_free(native); vr_json_document_free(wrapper); vr_json_document_free(out);
    vr_json_document_free(resident_doc); vr_json_document_free(control);
    return *body?200U:500U;
}
