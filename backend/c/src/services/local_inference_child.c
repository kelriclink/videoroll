#define _GNU_SOURCE
#include "videoroll/local_inference_child.h"
#if defined(VR_WITH_UNQUALIFIED_LOCAL_INFERENCE_CHILD) && VR_WITH_UNQUALIFIED_LOCAL_INFERENCE_CHILD == 1
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define REQUEST_MAX (256U*1024U)
#define RESPONSE_MAX (12U*1024U*1024U)
#define PATH_MAX_PRIVATE 4096U
struct vr_local_inference_child {
    pid_t pid;
    int pidfd, channel;
    bool poisoned, released_gate, close_attempted, mask_uncertain;
    const vr_local_child_proof *proof;
};
static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool active(int64_t deadline,const atomic_bool *c){
    int64_t n=now_ms();return n>=0&&n<deadline&&(!c||!atomic_load(c));
}
static bool canonical(const char *p){
    size_t n=p?strnlen(p,PATH_MAX_PRIVATE+1U):0;
    if(n<2U||n>PATH_MAX_PRIVATE||p[0]!='/'||p[n-1U]=='/')return false;
    size_t start=1;
    for(size_t i=1;i<=n;i++){
        if(i<n&&p[i]!='/'){
            unsigned char c=(unsigned char)p[i];
            if(c<33U||c>=127U||c==':'||c=='\\'||c=='=')return false;
        }else{
            size_t len=i-start;
            if(!len||(len==1U&&p[start]=='.')||(len==2U&&p[start]=='.'&&p[start+1U]=='.'))return false;
            start=i+1;
        }
    }
    return true;
}
static bool identity(const struct stat *a,const struct stat *b){
    return S_ISREG(a->st_mode)&&a->st_uid==0&&a->st_nlink==1&&!(a->st_mode&06022U)&&
        (a->st_mode&0111U)&&a->st_size>4&&a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&
        a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
        a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool executable(int fd,const struct stat *expected){
    struct stat a;unsigned char magic[4];
    return fd>=0&&!fstat(fd,&a)&&identity(&a,expected)&&pread(fd,magic,4,0)==4&&
        !memcmp(magic,"\177ELF",4)&&!fstat(fd,&a)&&identity(&a,expected);
}
static bool null_device(int fd){
    struct stat a;return fd>=0&&!fstat(fd,&a)&&S_ISCHR(a.st_mode)&&a.st_uid==0&&major(a.st_rdev)==1&&minor(a.st_rdev)==3;
}
static void close_once(int *fd){if(*fd>=0){int n=*fd;*fd=-1;(void)close(n);}}
static int pinfd(int fd){return fcntl(fd,F_DUPFD_CLOEXEC,4);}
static bool sole_disposition(void){
    struct sigaction sa;
    return !sigaction(SIGCHLD,NULL,&sa)&&sa.sa_handler==SIG_DFL&&!(sa.sa_flags&SA_NOCLDWAIT);
}
static int pidfd_for(pid_t p){
#ifdef SYS_pidfd_open
    return (int)syscall(SYS_pidfd_open,p,0);
#else
    (void)p;return -1;
#endif
}
static bool signal_own(int fd){
#ifdef SYS_pidfd_send_signal
    return fd>=0&&(syscall(SYS_pidfd_send_signal,fd,SIGKILL,NULL,0)==0||errno==ESRCH);
#else
    (void)fd;return false;
#endif
}
static bool wait_io(int fd,short events,int64_t deadline,const atomic_bool *cancel){
    while(active(deadline,cancel)){
        int64_t n=now_ms();if(n<0||n>=deadline)return false;
        int64_t left=deadline-n;int ms=left<20?(int)left:20;
        struct pollfd p={fd,events,0};
        int rc=poll(&p,1,ms);
        if(rc>0)return (p.revents&events)!=0;
        if(rc<0&&errno!=EINTR)return false;
    }
    return false;
}
static bool transfer(int fd,unsigned char *buf,size_t count,bool output,int64_t deadline,const atomic_bool *cancel){
    size_t at=0;
    while(at<count&&active(deadline,cancel)){
        ssize_t n=output?send(fd,buf+at,count-at,MSG_NOSIGNAL|MSG_DONTWAIT):recv(fd,buf+at,count-at,MSG_DONTWAIT);
        if(n>0){at+=(size_t)n;continue;}
        if(n<0&&errno==EINTR)continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)){
            if(!wait_io(fd,output?POLLOUT:POLLIN,deadline,cancel))return false;
            continue;
        }
        return false;
    }
    return at==count&&active(deadline,cancel);
}
static bool channel_clean(int fd){
    unsigned char byte;ssize_t n=recv(fd,&byte,1U,MSG_PEEK|MSG_DONTWAIT);
    return n<0&&(errno==EAGAIN||errno==EWOULDBLOCK);
}
static uint32_t be(const unsigned char *b){return ((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|((uint32_t)b[2]<<8)|b[3];}
static bool known_request(const unsigned char *f,size_t n){
    if(!f||n<5U||n>REQUEST_MAX+4U||be(f)!=n-4U)return false;
    yyjson_doc *d=yyjson_read((const char*)f+4U,n-4U,0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d),*key,*v,*kind=NULL;size_t i,m,count=0;
    if(yyjson_is_obj(root))yyjson_obj_foreach(root,i,m,key,v){
        if(yyjson_get_len(key)==4U&&!memcmp(yyjson_get_str(key),"kind",4U)){kind=v;++count;}
    }
    bool ok=count==1U&&yyjson_is_str(kind);
    if(ok){const char *k=yyjson_get_str(kind);size_t z=yyjson_get_len(kind);
        ok=(z==9U&&!memcmp(k,"embedding",9U))||(z==3U&&(!memcmp(k,"asr",3U)||!memcmp(k,"vad",3U)));}
    yyjson_doc_free(d);return ok; /* exact remaining typed path/model lives in proof */
}
static bool known_reply(const unsigned char *f,size_t n){
    if(!f||n<5U||be(f)!=n-4U)return false;
    yyjson_doc *d=yyjson_read((const char*)f+4U,n-4U,0);
    bool ok=d&&yyjson_is_obj(yyjson_doc_get_root(d));
    if(d)yyjson_doc_free(d);return ok; /* B121/B125 own result/error schema */
}
typedef struct {
    char ov[PATH_MAX_PRIVATE+64U],ov2[PATH_MAX_PRIVATE+64U],vad[PATH_MAX_PRIVATE+64U],
        libraries[2U*PATH_MAX_PRIVATE+64U],lock[PATH_MAX_PRIVATE+64U],cache[PATH_MAX_PRIVATE+64U],slots[64];
    char *values[12];
} environment;
static bool format(char *out,size_t cap,const char *key,const char *v){
    int n=snprintf(out,cap,"%s=%s",key,v);return n>0&&(size_t)n<cap;
}
static bool make_env(const vr_local_child_proof *p,environment *e){
    if(!canonical(p->executable_name)||!canonical(p->openvino_root)||!canonical(p->silero_root)||
       !canonical(p->gpu_lock)||(p->cache_root&&!canonical(p->cache_root))||p->gpu_slots<1U||p->gpu_slots>8U)return false;
    int n=snprintf(e->libraries,sizeof(e->libraries),"LD_LIBRARY_PATH=%s/runtime/3rdparty/tbb/lib:%s/runtime/lib/intel64",p->openvino_root,p->openvino_root);
    int slots=snprintf(e->slots,sizeof(e->slots),"VIDEOROLL_LOCAL_GPU_SLOTS=%u",p->gpu_slots);
    if(n<=0||(size_t)n>=sizeof(e->libraries)||slots<=0||(size_t)slots>=sizeof(e->slots)||
       !format(e->ov,sizeof(e->ov),"OPENVINO_INSTALL_DIR",p->openvino_root)||
       !format(e->ov2,sizeof(e->ov2),"VIDEOROLL_OPENVINO_RUNTIME",p->openvino_root)||
       !format(e->vad,sizeof(e->vad),"VIDEOROLL_SILERO_RUNTIME",p->silero_root)||
       !format(e->lock,sizeof(e->lock),"VIDEOROLL_LOCAL_GPU_LOCK",p->gpu_lock))return false;
    size_t i=0;e->values[i++]=e->ov;e->values[i++]=e->ov2;e->values[i++]=e->vad;
    e->values[i++]=e->libraries;e->values[i++]=e->lock;e->values[i++]=e->slots;
    e->values[i++]="HF_HUB_OFFLINE=1";e->values[i++]="TRANSFORMERS_OFFLINE=1";
    e->values[i++]="LANG=C.UTF-8";e->values[i++]="LC_ALL=C.UTF-8";
    if(p->cache_root){if(!format(e->cache,sizeof(e->cache),"VIDEOROLL_OPENVINO_CACHE_DIR",p->cache_root))return false;e->values[i++]=e->cache;}
    e->values[i]=NULL;return true;
}
/* All descriptors passed to child are >=4. Fixed inherited stdio only.
 * Gate byte sent only after parent obtained exact pidfd and revalidated proof.
 * The native executable is an owned ELF descriptor, not a path re-open. */
static void child_main(int executable_fd,int null_fd,int channel,pid_t parent,char *name,environment *env){
#if defined(SYS_close_range) && defined(SYS_execveat)
    sigset_t empty;struct sigaction reset={.sa_handler=SIG_DFL};
    /* Parent blocked catchable signals before _Fork. No inherited handler
     * may run during child descriptor preparation or launch gate. */
    if(sigemptyset(&empty)||sigemptyset(&reset.sa_mask))_exit(126);
    for(int sig=1;sig<NSIG;sig++)if(sig!=SIGKILL&&sig!=SIGSTOP&&
        sigaction(sig,&reset,NULL)!=0&&errno!=EINVAL)_exit(126);
    if(getppid()!=parent||prctl(PR_SET_PDEATHSIG,SIGKILL)<0||getppid()!=parent||
       prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)<0)_exit(126);
    if(dup2(channel,STDIN_FILENO)<0||dup2(channel,STDOUT_FILENO)<0||dup2(null_fd,STDERR_FILENO)<0||
       dup3(executable_fd,3,O_CLOEXEC)<0||syscall(SYS_close_range,4U,UINT_MAX,0U)<0)_exit(126);
    /* Close inherited parent socket end before waiting, so parent closing
     * the gate really yields EOF even if no pidfd could be obtained. */
    unsigned char gate=0;ssize_t n;
    do{n=read(STDIN_FILENO,&gate,1);}while(n<0&&errno==EINTR);
    if(n!=1||gate!='G'||getppid()!=parent||sigprocmask(SIG_SETMASK,&empty,NULL)!=0)_exit(126);
    char *argv[]={name,"--serve",NULL};
    (void)syscall(SYS_execveat,3,"",argv,env->values,AT_EMPTY_PATH);
#else
    (void)executable_fd;(void)null_fd;(void)channel;(void)parent;(void)name;(void)env;
#endif
    _exit(126);
}
vr_local_child_outcome vr_local_child_start(const vr_local_child_proof *p,int64_t deadline,
    const atomic_bool *cancel,vr_local_inference_child **out){
    if(!out||*out||!p||!p->verify||!active(deadline,cancel)||
       !p->verify(p->context,VR_LOCAL_CHILD_LAUNCH,NULL,0))return VR_LOCAL_CHILD_HELD;
    if(!sole_disposition())return VR_LOCAL_CHILD_HELD;
    environment env={0};
    if(!make_env(p,&env)||!executable(p->executable_fd,&p->executable_identity)||!null_device(p->null_fd))return VR_LOCAL_CHILD_HELD;
    vr_local_inference_child *h=calloc(1,sizeof(*h));if(!h)return VR_LOCAL_CHILD_HELD;
    h->pidfd=h->channel=-1;h->proof=p;
    int ex=pinfd(p->executable_fd),null=pinfd(p->null_fd),sv[2]={-1,-1},child=-1;
    if(ex<0||null<0||!executable(ex,&p->executable_identity)||!null_device(null)||
       socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,sv)<0||(child=pinfd(sv[1]))<0||
       !active(deadline,cancel)||!p->verify(p->context,VR_LOCAL_CHILD_LAUNCH,NULL,0))goto no_child;
    sigset_t all,prior;
    if(!sole_disposition()||sigfillset(&all)||pthread_sigmask(SIG_SETMASK,&all,&prior)!=0)goto no_child;
    pid_t parent=getpid(),pid=_Fork();
    if(pid==0)child_main(ex,null,child,parent,(char*)p->executable_name,&env);
    bool restored=pthread_sigmask(SIG_SETMASK,&prior,NULL)==0;
    if(pid<0){
        if(restored)goto no_child;
        h->mask_uncertain=h->poisoned=true;*out=h;
        close_once(&child);close_once(&sv[0]);close_once(&sv[1]);close_once(&ex);close_once(&null);
        return VR_LOCAL_CHILD_UNCERTAIN;
    }
    h->pid=pid;h->channel=sv[0];sv[0]=-1;
    close_once(&child);close_once(&sv[1]);close_once(&null);
    *out=h;h->mask_uncertain=!restored;
    if(sole_disposition())h->pidfd=pidfd_for(pid);
    unsigned char go='G';
    if(!restored||h->pidfd<0||!active(deadline,cancel)||!executable(ex,&p->executable_identity)||
       !p->verify(p->context,VR_LOCAL_CHILD_LAUNCH,NULL,0)||
       !transfer(h->channel,&go,1,true,deadline,cancel)){
        close_once(&ex);close_once(&h->channel);h->poisoned=true;
        return VR_LOCAL_CHILD_UNCERTAIN; /* child gate sees EOF, exact close owns reap */
    }
    close_once(&ex);h->released_gate=true;return VR_LOCAL_CHILD_OK;
no_child:
    close_once(&child);close_once(&sv[0]);close_once(&sv[1]);close_once(&ex);close_once(&null);free(h);
    return VR_LOCAL_CHILD_HELD;
}
vr_local_child_outcome vr_local_child_exchange(vr_local_inference_child *h,const vr_local_child_proof *p,
    const unsigned char *frame,size_t n,size_t cap,int64_t deadline,const atomic_bool *cancel,unsigned char **reply,size_t *bytes){
    if(h&&h->poisoned)return VR_LOCAL_CHILD_UNCERTAIN;
    if(!reply||!bytes||*reply||*bytes||!h||!h->released_gate||h->channel<0||p!=h->proof||
       !p->verify||cap<1U||cap>RESPONSE_MAX||!active(deadline,cancel)||!known_request(frame,n)||
       !p->verify(p->context,VR_LOCAL_CHILD_EXCHANGE,frame,n))return VR_LOCAL_CHILD_HELD;
    unsigned char prefix[4],*data=NULL;uint32_t length=0;
    if(!channel_clean(h->channel))goto unknown;
    if(!transfer(h->channel,(unsigned char*)frame,n,true,deadline,cancel)||
       !transfer(h->channel,prefix,4U,false,deadline,cancel))goto unknown;
    length=be(prefix);if(!length||length>cap)goto unknown;
    data=malloc((size_t)length+4U);if(!data)goto unknown;
    memcpy(data,prefix,4U);
    if(!transfer(h->channel,data+4U,length,false,deadline,cancel)||
       !known_reply(data,(size_t)length+4U)||!channel_clean(h->channel)||!active(deadline,cancel)||
       !p->verify(p->context,VR_LOCAL_CHILD_EXCHANGE,frame,n))goto unknown;
    *reply=data;*bytes=(size_t)length+4U;return VR_LOCAL_CHILD_OK;
unknown:
    if(data){vr_crypto_clear(data,(size_t)length+4U);free(data);}
    h->poisoned=true;close_once(&h->channel);return VR_LOCAL_CHILD_UNCERTAIN;
}
bool vr_local_child_alive(vr_local_inference_child *h){
    if(!h||h->poisoned||!h->released_gate||h->pidfd<0||h->channel<0||!sole_disposition())return false;
    struct pollfd p={h->pidfd,POLLIN,0};
    return poll(&p,1,0)==0&&channel_clean(h->channel);
}
vr_local_child_outcome vr_local_child_close(vr_local_inference_child **owned){
    if(!owned||!*owned)return VR_LOCAL_CHILD_HELD;
    vr_local_inference_child *h=*owned;if(h->close_attempted)return VR_LOCAL_CHILD_UNCERTAIN;
    h->close_attempted=true;close_once(&h->channel);
    h->poisoned=true;
    if(h->pid<=0||!sole_disposition())return VR_LOCAL_CHILD_UNCERTAIN;
    /* No numeric PID signal. Keep unreaped leader as sole waiter even if
     * pidfd allocation failed. EOF gate prevents launch in that case. */
    int status=0;pid_t rc;
    do{rc=waitpid(h->pid,&status,WNOHANG);}while(rc<0&&errno==EINTR);
    if(rc==0){
        if(!sole_disposition()||(h->pidfd>=0&&!signal_own(h->pidfd)))return VR_LOCAL_CHILD_UNCERTAIN;
        int64_t start=now_ms();if(start<0)return VR_LOCAL_CHILD_UNCERTAIN;
        while(now_ms()>=0&&now_ms()-start<2000){
            if(!sole_disposition())return VR_LOCAL_CHILD_UNCERTAIN;
            do{rc=waitpid(h->pid,&status,WNOHANG);}while(rc<0&&errno==EINTR);
            if(rc!=0)break;
            struct timespec pause={0,20000000L};(void)nanosleep(&pause,NULL);
        }
    }
    if(rc!=h->pid)return VR_LOCAL_CHILD_UNCERTAIN;
    h->pid=0;close_once(&h->pidfd);
    if(h->mask_uncertain)return VR_LOCAL_CHILD_UNCERTAIN;
    free(h);*owned=NULL;return VR_LOCAL_CHILD_OK;
}
#else
vr_local_child_outcome vr_local_child_start(const vr_local_child_proof *p,int64_t d,const atomic_bool *c,vr_local_inference_child **o){
    (void)p;(void)d;(void)c;(void)o;return VR_LOCAL_CHILD_HELD;
}
vr_local_child_outcome vr_local_child_exchange(vr_local_inference_child *h,const vr_local_child_proof *p,const unsigned char *f,size_t n,size_t cap,int64_t d,const atomic_bool *c,unsigned char **r,size_t *b){
    (void)h;(void)p;(void)f;(void)n;(void)cap;(void)d;(void)c;(void)r;(void)b;return VR_LOCAL_CHILD_HELD;
}
vr_local_child_outcome vr_local_child_close(vr_local_inference_child **o){(void)o;return VR_LOCAL_CHILD_HELD;}
bool vr_local_child_alive(vr_local_inference_child *h){(void)h;return false;}
#endif
