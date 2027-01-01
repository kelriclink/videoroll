#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include "videoroll/local_inference_devices.h"
#include "videoroll/crypto.h"
#include "local_inference_transport.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEVICE_FRAME_MAX (12U*1024U*1024U)
#define DEVICE_PATH_MAX 4096U
#define DEVICE_DEADLINE_MS 10000LL
/* Serialize short device probes and embedding requests in the API process. */
static pthread_mutex_t native_gate=PTHREAD_MUTEX_INITIALIZER;
static bool native_quarantined;

typedef struct {
    char *path;
    char *env[20];
    size_t count;
} device_config;

static int64_t now_ms(void) {
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000LL;
}
static bool alive(int64_t deadline,const atomic_bool *cancel) {
    int64_t now=now_ms();
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool gate_enter(int64_t deadline,const atomic_bool *cancel) {
    while(alive(deadline,cancel)) {
        int rc=pthread_mutex_trylock(&native_gate);
        if(!rc)return true;
        if(rc!=EBUSY)return false;
        struct timespec delay={0,10000000L};(void)nanosleep(&delay,NULL);
    }
    return false;
}
static bool absolute(const char *s) {
    return s&&s[0]=='/'&&strnlen(s,DEVICE_PATH_MAX+1U)<=DEVICE_PATH_MAX;
}
/* Operator environment, not HTTP input; permit canonicalized package
 * symlinks only to an entirely root-owned, non-writable real path. Root
 * package updates are outside the service-user trust boundary. */
static char *trusted_real(const char *path,bool executable) {
    if(!absolute(path))return NULL;
    char *real=realpath(path,NULL);
    if(!real||!absolute(real)){free(real);return NULL;}
    struct stat st;
    if(lstat("/",&st)||!S_ISDIR(st.st_mode)||st.st_uid||(st.st_mode&0022U))goto bad;
    for(char *p=real+1;*p;++p) {
        if(*p!='/')continue;
        *p=0;
        bool ok=!lstat(real,&st)&&S_ISDIR(st.st_mode)&&!st.st_uid&&!(st.st_mode&0022U);
        *p='/';if(!ok)goto bad;
    }
    if(lstat(real,&st)||st.st_uid||(st.st_mode&0022U))goto bad;
    if(executable?(!S_ISREG(st.st_mode)||!(st.st_mode&0111U)||(st.st_mode&06000U)):
       !S_ISDIR(st.st_mode))goto bad;
    return real;
bad:
    free(real);return NULL;
}
static const char *option(const char *key,const char *fallback) {
    const char *s=getenv(key);return s?s:fallback;
}
static bool env_add(device_config *cfg,const char *key,const char *value) {
    if(!value)return true;
    if(cfg->count>=sizeof(cfg->env)/sizeof(cfg->env[0])-1U||
       strnlen(value,DEVICE_PATH_MAX*3U+1U)>DEVICE_PATH_MAX*3U)return false;
    char *item=NULL;
    if(asprintf(&item,"%s=%s",key,value)<0)return false;
    cfg->env[cfg->count++]=item;return true;
}
static void config_clear(device_config *cfg) {
    free(cfg->path);
    for(size_t i=0;i<cfg->count;++i)free(cfg->env[i]);
    *cfg=(device_config){0};
}
static char *joined(const char *a,const char *b) {
    char *out=NULL;
    if(asprintf(&out,"%s/%s",a,b)<0)return NULL;
    return out;
}
static unsigned gpu_slots(void) {
    const char *p=getenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS");
    if(!p||!*p)return 1U;
    if(*p=='+')++p;
    if(!*p)return 1U;
    unsigned n=0;
    while(*p){if(*p<'0'||*p>'9')return 1U;n=n*10U+(unsigned)(*p++-'0');if(n>255U)return 1U;}
    return n<1U?1U:n>8U?8U:n;
}
static bool config_load(device_config *cfg,bool devices) {
    const char *custom=getenv("VIDEOROLL_C_INFERENCE");
    if(devices)cfg->path=custom&&*custom?trusted_real(custom,true):realpath(vr_asr_native_path(),NULL);
    else cfg->path=trusted_real(vr_embedding_inference_path(),true);
    char *ov=trusted_real(option("VIDEOROLL_V2_OPENVINO_RUNTIME","/opt/videoroll/runtime/openvino-2026.4.1"),false);
    char *vad=trusted_real(option("VIDEOROLL_V2_SILERO_RUNTIME","/opt/videoroll/runtime/silero-v6-ort-1.30.0"),false);
    char *tbb_path=ov?joined(ov,"runtime/3rdparty/tbb/lib"):NULL;
    char *lib_path=ov?joined(ov,"runtime/lib/intel64"):NULL;
    char *tbb=trusted_real(tbb_path,false),*lib=trusted_real(lib_path,false),*libraries=NULL;
    const char *lock=getenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK");
    const char *storage=getenv("VIDEOROLL_V2_STORAGE_ROOT");char *derived=NULL;
    if(!lock&&storage)lock=derived=joined(storage,".local-inference-gpu.lock");
    char slots[4];(void)snprintf(slots,sizeof(slots),"%u",gpu_slots());
    bool ok=cfg->path&&ov&&(devices||vad)&&tbb&&lib&&(devices||absolute(lock))&&!strchr(tbb,':')&&!strchr(lib,':')&&
        asprintf(&libraries,"%s:%s",tbb,lib)>=0;
    const char *inherit[]={"PATH","HOME","LANG","LC_ALL","CUDA_VISIBLE_DEVICES","ONEAPI_DEVICE_SELECTOR","ZE_AFFINITY_MASK"};
    for(size_t i=0;ok&&i<sizeof(inherit)/sizeof(inherit[0]);++i)
        ok=env_add(cfg,inherit[i],getenv(inherit[i]));
    if(ok)ok=env_add(cfg,"OPENVINO_INSTALL_DIR",ov)&&env_add(cfg,"VIDEOROLL_OPENVINO_RUNTIME",ov)&&
        env_add(cfg,"VIDEOROLL_SILERO_RUNTIME",vad)&&env_add(cfg,"LD_LIBRARY_PATH",libraries)&&
        env_add(cfg,"VIDEOROLL_OPENVINO_CACHE_DIR",getenv("VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR"))&&
        env_add(cfg,"VIDEOROLL_OPENVINO_METRICS_BRIDGE",getenv("VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE"))&&
        env_add(cfg,"HF_HUB_OFFLINE","1")&&env_add(cfg,"TRANSFORMERS_OFFLINE","1")&&
        env_add(cfg,"VIDEOROLL_LOCAL_GPU_LOCK",lock)&&env_add(cfg,"VIDEOROLL_LOCAL_GPU_SLOTS",slots);
    free(ov);free(vad);free(tbb_path);free(lib_path);free(tbb);free(lib);free(libraries);free(derived);
    return ok;
}
static bool nonblock(int fd) {
    int flags=fcntl(fd,F_GETFL);
    return flags>=0&&fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
}
static bool wait_io(int fd,short events,int64_t deadline,const atomic_bool *cancel) {
    while(alive(deadline,cancel)) {
        struct pollfd p={fd,events,0};
        int rc=poll(&p,1U,20);
        if(rc>0)return (p.revents&(events|POLLHUP|POLLERR))!=0;
        if(rc<0&&errno!=EINTR)return false;
    }
    return false;
}
/* A dead child must not deliver SIGPIPE to the worker. Only consume the
 * signal caused by this write, preserving the calling thread's signal mask. */
ssize_t vr_inference_pipe_write(int fd,const void *buf,size_t n){
    sigset_t set,old,pending;
    sigemptyset(&set);sigaddset(&set,SIGPIPE);
    if(pthread_sigmask(SIG_BLOCK,&set,&old)){errno=EIO;return -1;}
    bool prior=sigpending(&pending)||sigismember(&pending,SIGPIPE);
    ssize_t result=write(fd,buf,n);int cause=errno;
    if(result<0&&cause==EPIPE&&!prior){
        struct timespec zero={0};
        while(sigtimedwait(&set,NULL,&zero)<0&&errno==EINTR){}
    }
    pthread_sigmask(SIG_SETMASK,&old,NULL);errno=cause;return result;
}
static bool send_bytes(int fd,const void *data,size_t length,int64_t deadline,
    const atomic_bool *cancel) {
    const unsigned char *frame=data;
    size_t used=0;
    while(used<length&&alive(deadline,cancel)) {
        ssize_t n=vr_inference_pipe_write(fd,frame+used,length-used);
        if(n>0)used+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) {
            if(!wait_io(fd,POLLOUT,deadline,cancel))return false;
        } else return false;
    }
    return used==length&&alive(deadline,cancel);
}
static bool read_exact(int fd,unsigned char *buf,size_t total,int64_t deadline,const atomic_bool *cancel) {
    size_t used=0;
    while(used<total&&alive(deadline,cancel)) {
        ssize_t n=read(fd,buf+used,total-used);
        if(n>0)used+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) {
            if(!wait_io(fd,POLLIN,deadline,cancel))return false;
        } else return false;
    }
    return used==total&&alive(deadline,cancel);
}
/* Observe before signalling. This thread is the sole waiter for its child;
 * keep the waitable leader identity until group termination. */
static bool kill_reap(pid_t pid) {
    if(pid<=1)return false;
    siginfo_t info;
    int rc;
    do{memset(&info,0,sizeof(info));rc=waitid(P_PID,(id_t)pid,&info,WEXITED|WNOHANG|WNOWAIT);}
    while(rc<0&&errno==EINTR);
    if(rc<0||(info.si_pid&&info.si_pid!=pid))return false;
    int group=kill(-pid,SIGKILL);
    if(info.si_pid==0&&kill(pid,SIGKILL)&&errno!=ESRCH&&group)return false;
    int64_t now=now_ms();
    if(now<0)return false;
    int64_t deadline=now+1000;
    do {
        pid_t got=waitpid(pid,NULL,WNOHANG);
        if(got==pid)return true;
        if(got<0&&errno!=EINTR)return false;
        const struct timespec pause={.tv_nsec=10000000L};
        (void)nanosleep(&pause,NULL);
    } while(alive(deadline,NULL));
    return false;
}
/* Reject serde's 128th enclosing container before recursively projecting
 * an arbitrary result Value. The regular JSON parser validates syntax. */
bool vr_inference_depth_ok(const unsigned char *p,size_t n) {
    size_t depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i) {
        unsigned char c=p[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quote&&!depth;
}
static void close_fd(int fd){if(fd>=0)close(fd);}

static vr_native_reply native_request(bool devices,const char *request,size_t length,
    int64_t deadline,const atomic_bool *cancel,vr_json_document **result,
    vr_json_value *value,vr_error *error) {
    *result=NULL;*value=NULL;
    if(!request||!length||length>256U*1024U||!gate_enter(deadline,cancel))
        return VR_NATIVE_REPLY_FAILED;
    device_config cfg={0};
    int input[2]={-1,-1},output[2]={-1,-1},nullfd=-1;
    unsigned char *buf=NULL;uint32_t n=0;pid_t pid=-1;
    vr_native_reply status=VR_NATIVE_REPLY_FAILED;
    vr_json_document *doc=NULL;
    struct sigaction action;
    if(native_quarantined||!alive(deadline,cancel)||sigaction(SIGCHLD,NULL,&action)||
       action.sa_handler!=SIG_DFL||(action.sa_flags&SA_NOCLDWAIT)||!config_load(&cfg,devices))goto done;
    if(!alive(deadline,cancel)||pipe2(input,O_CLOEXEC)||
       pipe2(output,O_CLOEXEC))goto done;
    nullfd=open("/dev/null",O_WRONLY|O_CLOEXEC);
    if(input[0]<3||input[1]<3||output[0]<3||output[1]<3||nullfd<3||
       !nonblock(input[1])||!nonblock(output[0])||!alive(deadline,cancel))goto done;
    /* Block handlers during descriptor preparation and restore default child signals. */
    sigset_t all,prior;
    if(sigfillset(&all)||pthread_sigmask(SIG_SETMASK,&all,&prior))goto done;
    char *argv[]={cfg.path,"--serve",NULL};pid_t parent=getpid();
    pid=_Fork();
    if(pid==0) {
        struct sigaction reset={.sa_handler=SIG_DFL};sigset_t empty;
        if(sigemptyset(&reset.sa_mask)||sigemptyset(&empty))_exit(127);
        for(int sig=1;sig<NSIG;++sig)
            if(sig!=SIGKILL&&sig!=SIGSTOP&&sigaction(sig,&reset,NULL)&&errno!=EINVAL)_exit(127);
        if(prctl(PR_SET_PDEATHSIG,SIGKILL,0L,0L,0L)||getppid()!=parent||
           prctl(PR_SET_NO_NEW_PRIVS,1L,0L,0L,0L)||setpgid(0,0)||
           dup2(input[0],STDIN_FILENO)<0||dup2(output[1],STDOUT_FILENO)<0||
           dup2(nullfd,STDERR_FILENO)<0||close_range(3U,~0U,0U)||
           sigprocmask(SIG_SETMASK,&empty,NULL))_exit(127);
        execve(cfg.path,argv,cfg.env);_exit(127);
    }
    if(pthread_sigmask(SIG_SETMASK,&prior,NULL)||pid<=1)goto done;
    (void)setpgid(pid,pid);
    close_fd(input[0]);input[0]=-1;close_fd(output[1]);output[1]=-1;
    close_fd(nullfd);nullfd=-1;
    unsigned char header[]={ (unsigned char)(length>>24U), (unsigned char)(length>>16U),
        (unsigned char)(length>>8U), (unsigned char)length };
    if(!send_bytes(input[1],header,sizeof(header),deadline,cancel)||
       !send_bytes(input[1],request,length,deadline,cancel)||
       !read_exact(output[0],header,sizeof(header),deadline,cancel))goto done;
    n=((uint32_t)header[0]<<24U)|((uint32_t)header[1]<<16U)|((uint32_t)header[2]<<8U)|header[3];
    if(!n||n>DEVICE_FRAME_MAX||!(buf=malloc(n))||!read_exact(output[0],buf,n,deadline,cancel))goto done;
    /* A complete error frame may arrive adjacent to EOF. No second frame is read. */
    if(!kill_reap(pid)){status=VR_NATIVE_REPLY_UNREAPED;pid=-1;goto done;}pid=-1;
    if(!alive(deadline,cancel)||!vr_inference_depth_ok(buf,n)||!vr_json_parse((const char*)buf,n,DEVICE_FRAME_MAX,&doc,error))goto done;
    vr_json_value root=vr_json_root_value(doc);
    bool accepted=false;
    vr_json_value flag=vr_json_object_get_last_value(doc,root,"ok");
    vr_json_value returned=vr_json_object_get_last_value(doc,root,"result");
    if(!vr_json_value_is_bool(doc,flag,&accepted)||!accepted||!returned||!alive(deadline,cancel))goto done;
    *result=doc;*value=returned;doc=NULL;status=VR_NATIVE_REPLY_OK;
done:
    close_fd(input[0]);close_fd(input[1]);close_fd(output[0]);close_fd(output[1]);close_fd(nullfd);
    if(pid>1&&!kill_reap(pid))status=VR_NATIVE_REPLY_UNREAPED;
    if(status==VR_NATIVE_REPLY_UNREAPED)native_quarantined=true;
    if(buf){vr_crypto_clear(buf,n);free(buf);}
    vr_json_document_free(doc);config_clear(&cfg);
    (void)pthread_mutex_unlock(&native_gate);
    return status;
}

vr_native_reply vr_embedding_inference_request(const char *request,size_t length,
    int64_t deadline,const atomic_bool *cancel,vr_json_document **result,
    vr_json_value *value,vr_error *error) {
    *result=NULL;*value=NULL;
    /* The retained compatibility binary also implements historical ASR/VAD.
     * Do not let a new caller accidentally restore those retired paths. */
    vr_json_document *doc=NULL;const char *kind=NULL;size_t kind_len=0;
    bool embedding=request&&length&&length<=256U*1024U&&
        vr_inference_depth_ok((const unsigned char *)request,length)&&
        vr_json_parse(request,length,256U*1024U,&doc,error)&&
        vr_json_root_is_object(doc)&&vr_json_object_key_count(doc,"kind")==1U&&
        vr_json_object_string(doc,"kind",&kind,&kind_len)&&kind_len==9U&&!memcmp(kind,"embedding",9U);
    vr_json_document_free(doc);
    if(!embedding){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"compatibility adapter accepts embedding requests only");
        return VR_NATIVE_REPLY_FAILED;
    }
    return native_request(false,request,length,deadline,cancel,result,value,error);
}

bool vr_local_inference_devices(const atomic_bool *cancel,vr_json_document **result,
    vr_json_value *value,vr_error *error) {
    *result=NULL;*value=NULL;
    int64_t now=now_ms();if(now<0)return false;
    static const char request[]="{\"kind\":\"devices\"}";
    if(native_request(true,request,sizeof(request)-1U,now+DEVICE_DEADLINE_MS,
            cancel,result,value,error)!=VR_NATIVE_REPLY_OK)return false;
    *value=vr_json_object_get_last_value(*result,*value,"devices");
    return true;
}
