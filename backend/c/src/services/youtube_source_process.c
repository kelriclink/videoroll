#define _GNU_SOURCE
#include "videoroll/youtube_source_process.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#if defined(VR_YOUTUBE_SOURCE_PROCESS_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_SOURCE_PROCESS_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY == 1 && defined(__linux__) && defined(__x86_64__)
#define VR_SOURCE_PROCESS_ENABLED 1
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <linux/close_range.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif
#define SOURCE_STDOUT_MAX (20U*1024U*1024U)
#define SOURCE_STDERR_MAX (1U*1024U*1024U)

struct vr_youtube_source_process {
    vr_youtube_subscription_due *claim; /* borrowed, must outlive handle */
    vr_youtube_subscription_phase phase;
    vr_youtube_source_process_outcome outcome;
    vr_source_provider_delivery delivery;
    unsigned char *body;
    int pidfd,started_pidfd;pid_t pid,started_pid,producer_pid;uint64_t sequence;
    const atomic_bool *cancel;
#if defined(VR_SOURCE_PROCESS_ENABLED)
    pthread_t producer_thread;
#endif
    bool child_started,child_pidfd_proven,reaped,kill_attempted,mask_uncertain,close_uncertain,cleanup_verified,delivery_taken,application_uncertain;
    int wait_status,failed_close_fd[16],failed_close_errno[16];size_t failed_close_count;
    unsigned char body_sha256[32];
};
static void process_free(vr_youtube_source_process *p){
    if(!p)return;
    if(p->body){vr_crypto_clear(p->body,p->delivery.body_length);free(p->body);}
    free(p);
}
#if defined(VR_SOURCE_PROCESS_ENABLED)
static bool live(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int64_t mono_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool ns_distinct(const char *self,int a,int b,int type){
    struct stat x,y,z;
    return a>=3&&b>=3&&ioctl(a,NS_GET_NSTYPE)==type&&ioctl(b,NS_GET_NSTYPE)==type&&
        !stat(self,&x)&&!fstat(a,&y)&&!fstat(b,&z)&&
        (x.st_dev!=y.st_dev||x.st_ino!=y.st_ino)&&(x.st_dev!=z.st_dev||x.st_ino!=z.st_ino);
}
static bool same_inode(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino;
}
static bool exact_read(int fd,void *buf,size_t n,off_t off){
    unsigned char *p=buf;while(n){ssize_t r=pread(fd,p,n,off);if(r<0&&errno==EINTR)continue;
        if(r<=0)return false;p+=r;n-=(size_t)r;off+=r;}return true;
}
/* Only a sealed synthetic static ELF fixture, no interpreter/script or
 * dynamic loader. SHA is trusted independently reviewed fixture identity.
 * F_SEAL_WRITE+GROW+SHRINK+SEAL pins bytes despite writable aliases. */
static bool executable_ok(int fd,const unsigned char expected[32]){
    struct stat st;Elf64_Ehdr h;
    if(fd<3||fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_uid!=geteuid()||
       (st.st_mode&0777)!=0500||st.st_size<(off_t)sizeof(h)||st.st_size>64*1024*1024)return false;
    int seals=fcntl(fd,F_GET_SEALS),wanted=F_SEAL_SEAL|F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK;
    if(seals<0||(seals&wanted)!=wanted||!exact_read(fd,&h,sizeof(h),0)||
       memcmp(h.e_ident,ELFMAG,SELFMAG)||h.e_ident[EI_CLASS]!=ELFCLASS64||h.e_ident[EI_DATA]!=ELFDATA2LSB||
       h.e_machine!=EM_X86_64||(h.e_type!=ET_EXEC&&h.e_type!=ET_DYN)||h.e_phentsize!=sizeof(Elf64_Phdr)||
       !h.e_phnum||h.e_phnum>128||h.e_phoff>(uint64_t)st.st_size||
       (uint64_t)h.e_phnum*sizeof(Elf64_Phdr)>(uint64_t)st.st_size-h.e_phoff)return false;
    for(unsigned i=0;i<h.e_phnum;i++){
        Elf64_Phdr ph;if(!exact_read(fd,&ph,sizeof(ph),(off_t)(h.e_phoff+i*sizeof(ph)))||ph.p_type==PT_INTERP)return false;
    }
    EVP_MD_CTX *digest=EVP_MD_CTX_new();if(!digest)return false;
    unsigned char data[16384],hash[32];unsigned len=0;bool ok=EVP_DigestInit_ex(digest,EVP_sha256(),NULL)==1;
    for(off_t off=0;ok&&off<st.st_size;){
        size_t n=(uint64_t)(st.st_size-off)>sizeof(data)?sizeof(data):(size_t)(st.st_size-off);
        ok=exact_read(fd,data,n,off)&&EVP_DigestUpdate(digest,data,n)==1;off+=(off_t)n;
    }
    ok=ok&&EVP_DigestFinal_ex(digest,hash,&len)==1&&len==32&&vr_crypto_constant_time_equal(hash,expected,32);
    vr_crypto_clear(data,sizeof(data));vr_crypto_clear(hash,sizeof(hash));EVP_MD_CTX_free(digest);return ok;
}
/* Dedicated fixture process only: no concurrent reaper or other app
 * threads. SIGCHLD default disposition is required for exact waitpid. */
static void failed_close(vr_youtube_source_process *p,int fd,int error){
    p->close_uncertain=true;
    if(p->failed_close_count<sizeof(p->failed_close_fd)/sizeof(p->failed_close_fd[0])){
        size_t i=p->failed_close_count++;p->failed_close_fd[i]=fd;p->failed_close_errno[i]=error;
    }
}
static bool sole_reaper(vr_youtube_source_process *p){
    struct sigaction a;
    if(sigaction(SIGCHLD,NULL,&a)!=0||a.sa_handler!=SIG_DFL||(a.sa_flags&SA_NOCLDWAIT))return false;
    DIR *d=opendir("/proc/self/task");if(!d)return false;
    unsigned threads=0;bool ok=true;
    for(;;){
        errno=0;struct dirent *ent=readdir(d);
        if(!ent){if(errno)ok=false;break;}
        if(!strcmp(ent->d_name,".")||!strcmp(ent->d_name,".."))continue;
        if(++threads>1U){ok=false;break;}
    }
    int fd=dirfd(d);if(closedir(d)!=0){failed_close(p,fd,errno);ok=false;}
    return ok&&threads==1U;
}
/* Independent one-shot exec proof is not implemented. Linux execveat
 * ignores dirfd for nonempty absolute path even with AT_EMPTY_PATH;
 * seccomp cannot inspect the pathname pointer. Neither a compile macro
 * nor caller-provided facts can bypass this additional hard false.
 * Future exact sealed fixture post-exec deny filter or independently
 * enforced executable filesystem namespace must qualify before launch. */
static bool executable_namespace_authority(void){return false;}
static bool gate_ok(const vr_youtube_source_process_gate *g,vr_youtube_source_process *p){
    if(!g||!g->independently_qualified_fixture||!g->exclusive_reaper||!geteuid()||
       getuid()!=geteuid()||getgid()!=getegid()||!sole_reaper(p)||g->scratch_fd<3||g->scratch_fd==g->executable_fd||
       !ns_distinct("/proc/self/ns/net",g->parent_net_fd,g->host_net_fd,CLONE_NEWNET)||
       !ns_distinct("/proc/self/ns/mnt",g->parent_mount_fd,g->host_mount_fd,CLONE_NEWNS))return false;
    struct stat d,c,path;
    if(fstat(g->scratch_fd,&d)||!S_ISDIR(d.st_mode)||d.st_uid!=geteuid()||d.st_gid!=getegid()||
       (d.st_mode&0777)!=0700||d.st_dev!=g->scratch_dev||d.st_ino!=g->scratch_ino)return false;
    if(g->cookie_fd!=-1){
        /* Marker only: fixed name under owned scratch, no symlink/alias,
         * private mode, exact opened descriptor. No actual cookie data read
         * or returned by this adapter; genuine cookie use is still held. */
        if(g->cookie_fd<3||g->cookie_fd==g->scratch_fd||g->cookie_fd==g->executable_fd||
           fstat(g->cookie_fd,&c)||!S_ISREG(c.st_mode)||c.st_uid!=geteuid()||c.st_gid!=getegid()||
           (c.st_mode&0777)!=0600||c.st_nlink!=1||c.st_size<0||c.st_size>4096||
           fstatat(g->scratch_fd,"cookies.txt",&path,AT_SYMLINK_NOFOLLOW)||!same_inode(&c,&path))return false;
    }
    return executable_ok(g->executable_fd,g->executable_sha256);
}
/* Allow only static fixture syscalls: no open/socket/connect/clone/fork,
 * execve, setns, mount, signals to other processes, or FD acquisition.
 * Initial execveat FD is pinned and CLOEXEC. This does NOT prevent second
 * execveat with a nonempty absolute pathname ignoring dirfd; independent
 * executable_namespace_authority() is hard false until one-shot proof.
 * x32 syscall numbers fail the ordinary exact allowlist. Kernel denies
 * descendants and network/file opens while this filter applies.
 * Full yt-dlp (threads/files/transport) deliberately cannot run this profile. */
#define ALLOW(call) BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_##call,0,1), BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW)
static bool child_filter(unsigned execfd){
    struct sock_filter f[]={
        BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,arch)),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,AUDIT_ARCH_X86_64,1,0),
        BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,nr)),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_execveat,0,6),
        BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0])),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,execfd,0,3),
        BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[4])),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,AT_EMPTY_PATH,0,1),
        BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|EPERM),
        ALLOW(read),ALLOW(write),ALLOW(close),ALLOW(fstat),ALLOW(lseek),
        ALLOW(mmap),ALLOW(mprotect),ALLOW(munmap),ALLOW(brk),ALLOW(madvise),
        ALLOW(rt_sigaction),ALLOW(rt_sigprocmask),ALLOW(rt_sigreturn),
        ALLOW(arch_prctl),ALLOW(set_tid_address),ALLOW(set_robust_list),ALLOW(rseq),
        ALLOW(futex),ALLOW(clock_gettime),ALLOW(getrandom),ALLOW(getpid),ALLOW(gettid),
        ALLOW(exit),ALLOW(exit_group),
        BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|EPERM)
    };
    struct sock_fprog p={.len=(unsigned short)(sizeof(f)/sizeof(f[0])),.filter=f};
    return syscall(SYS_prctl,PR_SET_NO_NEW_PRIVS,1,0,0,0)==0&&
           syscall(SYS_seccomp,SECCOMP_SET_MODE_FILTER,0,&p)==0;
}
#undef ALLOW
static _Noreturn void child_exit(int status){(void)syscall(SYS_exit_group,status);for(;;){}}
static _Noreturn void launch_child(pid_t parent,int exe,int dir,int input,int output,int errors,char *const argv[]){
    char *const env[]={"LC_ALL=C","HOME=.","TMPDIR=.",NULL};
    if(syscall(SYS_getppid)!=(long)parent||syscall(SYS_prctl,PR_SET_PDEATHSIG,SIGKILL,0,0,0)!=0||
       syscall(SYS_getppid)!=(long)parent||
       dup2(input,STDIN_FILENO)<0||dup2(output,STDOUT_FILENO)<0||dup2(errors,STDERR_FILENO)<0||
       fchdir(dir)<0||syscall(SYS_close_range,3U,~0U,CLOSE_RANGE_CLOEXEC)<0||
       !child_filter((unsigned)exe))child_exit(125);
    (void)syscall(SYS_execveat,exe,"",argv,env,AT_EMPTY_PATH);child_exit(126);
}
static bool close_fd(vr_youtube_source_process *p,int *fd){
    if(*fd<0)return true;int owned=*fd;*fd=-1;
    if(!close(owned))return true;
    failed_close(p,owned,errno);return false; /* never retry numeric fd */
}
static bool make_pipe(int p[2],bool nonblock_read){
    if(pipe2(p,O_CLOEXEC)!=0)return false;
    if(p[0]<3||p[1]<3)return false;
    return !nonblock_read||fcntl(p[0],F_SETFL,O_NONBLOCK)==0;
}
static bool wait_child(vr_youtube_source_process *p,int *status){
    if(p->pid<=0)return p->reaped||!p->child_started;
    pid_t r=waitpid(p->pid,status,WNOHANG);
    if(r==p->pid){p->pid=0;p->reaped=true;p->wait_status=*status;if(p->child_pidfd_proven)(void)close_fd(p,&p->pidfd);return true;}
    return false;
}
static bool terminate_child(vr_youtube_source_process *p){
    if(p->pid<=0)return p->reaped||!p->child_started;
    int status;if(wait_child(p,&status))return true;
    if(!p->child_pidfd_proven||p->pidfd<0||p->kill_attempted)return false;
    p->kill_attempted=true;
    if(syscall(SYS_pidfd_send_signal,p->pidfd,SIGKILL,NULL,0)!=0&&errno!=ESRCH)return false;
    int64_t start=mono_ms();if(start<0)return false;
    for(;;){
        if(wait_child(p,&status))return true;
        int64_t now=mono_ms();if(now<0||now-start>=5000)return false;
        struct pollfd q={p->pidfd,POLLIN,0};if(poll(&q,1,50)<0&&errno!=EINTR)return false;
    }
}
/* Round-robin each pipe, never let continuous stdout starve stderr or
 * deadline. Stderr bytes counted/discarded, no credential-bearing output. */
static int drain_pipe(vr_youtube_source_process *p,int *fd,unsigned char *out,size_t *used,size_t cap){
    unsigned char scratch[8192];ssize_t n=read(*fd,scratch,sizeof(scratch));
    if(n>0){
        if((size_t)n>cap-*used){vr_crypto_clear(scratch,sizeof(scratch));return 2;}
        if(out)memcpy(out+*used,scratch,(size_t)n);
        *used+=(size_t)n;vr_crypto_clear(scratch,sizeof(scratch));return 1;
    }
    if(!n)return close_fd(p,fd)?0:-1;
    return errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK?1:-1;
}
#endif
vr_youtube_source_process_outcome vr_youtube_source_process_run(
    vr_youtube_subscription_due *claim,const vr_youtube_source_process_gate *g,
    const vr_youtube_source_process_options *options,const atomic_bool *cancel,
    vr_youtube_source_process **owner,vr_error *e){
#if !defined(VR_SOURCE_PROCESS_ENABLED)
    (void)claim;(void)g;(void)options;(void)cancel;(void)owner;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic YouTube source process gate disabled");return VR_SOURCE_PROCESS_HELD;
#else
    vr_youtube_subscription_intent intent;
    if(!executable_namespace_authority()||!owner||*owner||!options||!e||!live(cancel)||!g||!g->independently_qualified_fixture||
       !g->exclusive_reaper||!options->reviewed_default_user_agent_and_empty_extractor_config||
       !vr_youtube_subscription_view(claim,&intent)||
       (intent.phase!=VR_SUB_PRIMARY&&intent.phase!=VR_SUB_SHORTS)||
       (options->socket_timeout_present&&(!options->socket_timeout_seconds||options->socket_timeout_seconds>240U))){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic YouTube source process proof held");return VR_SOURCE_PROCESS_HELD;
    }
    vr_youtube_source_process *p=calloc(1,sizeof(*p));
    if(!p){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"synthetic source process owner allocation failed");return VR_SOURCE_PROCESS_INTERNAL;}
    p->pidfd=-1;p->started_pidfd=-1;p->claim=claim;p->phase=intent.phase;p->outcome=VR_SOURCE_PROCESS_HELD;
    p->cancel=cancel;p->producer_pid=getpid();p->producer_thread=pthread_self();
    p->sequence=intent.phase==VR_SUB_PRIMARY?1U:2U; /* flat phase ordinal */
    if(!gate_ok(g,p)){
        if(p->close_uncertain)*owner=p;else process_free(p);
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source execution gate held");return VR_SOURCE_PROCESS_HELD;
    }
    vr_youtube_source_process_gate local=*g;
    local.executable_fd=fcntl(g->executable_fd,F_DUPFD_CLOEXEC,3);
    local.scratch_fd=fcntl(g->scratch_fd,F_DUPFD_CLOEXEC,3);
    if(local.executable_fd<0||local.scratch_fd<0||!gate_ok(&local,p)){
        (void)close_fd(p,&local.executable_fd);(void)close_fd(p,&local.scratch_fd);
        if(p->close_uncertain)*owner=p;else process_free(p);
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source execution descriptor fence held");return VR_SOURCE_PROCESS_HELD;
    }
    char timeout[16];
    (void)snprintf(timeout,sizeof(timeout),"%u",options->socket_timeout_seconds);
    const char *ua="Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
    const char *args[32];size_t argc=0;
#define ARG(x) args[argc++]=(x)
    ARG("yt-dlp");ARG("--ignore-config");ARG("--flat-playlist");ARG("--dump-json");ARG("--no-warnings");ARG("--no-playlist-reverse");
    if(options->proxy_marker){ARG("--proxy");ARG("http://127.0.0.1:9");}
    if(g->cookie_fd!=-1){ARG("--cookies");ARG("cookies.txt");}
    ARG("--retries");ARG("3");ARG("--fragment-retries");ARG("3");ARG("--user-agent");ARG(ua);
    if(options->socket_timeout_present){ARG("--socket-timeout");ARG(timeout);}
    if(options->compatibility){ARG("--extractor-args");ARG("youtube:player_client=default,web_embedded");}
    ARG("--");ARG(intent.derived_url);ARG(NULL);
#undef ARG
    p->body=malloc(SOURCE_STDOUT_MAX);
    int in[2]={-1,-1},out[2]={-1,-1},err[2]={-1,-1};
    size_t stderr_used=0;
    bool failed=false,held=true;
    int status=0;
    int64_t start=mono_ms();
    if(!p->body||start<0||!make_pipe(in,false)||!make_pipe(out,true)||!make_pipe(err,true)||!live(cancel))goto done;
    if(!close_fd(p,&in[1]))goto done; /* EOF, like Rust Stdio::null */
    /* clone3 creates an exact pidfd atomically. No atfork handlers or
     * unpinned PID signaling. Child only async-safe descriptor operations
     * and raw syscalls before sealed exec; no DB or allocation. */
    struct clone_args ca={.flags=CLONE_PIDFD,.pidfd=(uintptr_t)&p->pidfd,.exit_signal=SIGCHLD};
    /* Mask catchable signals across the raw clone to prevent inherited
     * application handlers in the pre-seccomp child. Child stays masked;
     * actual yt-dlp signal semantics are outside this static fixture. */
    sigset_t all,prior;
    if(!live(cancel)||!sole_reaper(p)||sigfillset(&all))goto done;
    if(pthread_sigmask(SIG_SETMASK,&all,&prior)!=0){p->mask_uncertain=true;goto done;}
    pid_t parent=getpid();
    long child=syscall(SYS_clone3,&ca,sizeof(ca));
    if(child==0)launch_child(parent,local.executable_fd,local.scratch_fd,in[0],out[1],err[1],(char *const*)args);
    if(child>0){
        p->pid=(pid_t)child;p->started_pid=(pid_t)child;p->child_started=true;p->started_pidfd=p->pidfd;
        int flags=p->pidfd>=3?fcntl(p->pidfd,F_GETFD):-1;
        p->child_pidfd_proven=flags>=0&&(flags&FD_CLOEXEC)&&p->pidfd!=local.executable_fd&&p->pidfd!=local.scratch_fd&&
            p->pidfd!=in[0]&&p->pidfd!=in[1]&&p->pidfd!=out[0]&&p->pidfd!=out[1]&&p->pidfd!=err[0]&&p->pidfd!=err[1];
        if(!p->child_pidfd_proven&&p->pidfd>=0){
            /* Impossible alias/unknown pidfd: retain number, remove any
             * matching cleanup slot so no guessed or duplicate close. */
            int *slots[]={&local.executable_fd,&local.scratch_fd,&in[0],&in[1],&out[0],&out[1],&err[0],&err[1]};
            for(size_t i=0;i<sizeof(slots)/sizeof(slots[0]);i++)if(*slots[i]==p->pidfd)*slots[i]=-1;
        }
    }
    int restore=pthread_sigmask(SIG_SETMASK,&prior,NULL);if(restore!=0)p->mask_uncertain=true;
    (void)close_fd(p,&local.executable_fd);(void)close_fd(p,&local.scratch_fd);
    if(child<=0||restore!=0||p->close_uncertain||!p->child_pidfd_proven)goto done;
    (void)close_fd(p,&in[0]);(void)close_fd(p,&out[1]);(void)close_fd(p,&err[1]);
    if(p->close_uncertain)goto done;
    for(;;){
        if(!live(cancel))break;
        int64_t now=mono_ms();if(now<0)break;
        if(now-start>=240000){failed=true;held=false;break;}
        int a=out[0]>=0?drain_pipe(p,&out[0],p->body,&p->delivery.body_length,SOURCE_STDOUT_MAX):0;
        int b=err[0]>=0?drain_pipe(p,&err[0],NULL,&stderr_used,SOURCE_STDERR_MAX):0;
        if(a<0||b<0||b==2)break;
        if(a==2){failed=true;held=false;break;}
        if(out[0]<0&&err[0]<0&&wait_child(p,&status)){
            if(!WIFEXITED(status)||WEXITSTATUS(status)==125||WEXITSTATUS(status)==126)break;
            p->delivery.transfer_completed=true;p->delivery.process_exit_code=WEXITSTATUS(status);
            failed=WEXITSTATUS(status)!=0;held=false;break;
        }
        struct pollfd f[3]={{out[0],POLLIN|POLLHUP,0},{err[0],POLLIN|POLLHUP,0},{p->pidfd,POLLIN,0}};
        if(poll(f,3,50)<0&&errno!=EINTR)break;
    }
done:
    (void)close_fd(p,&local.executable_fd);(void)close_fd(p,&local.scratch_fd);
    (void)close_fd(p,&in[0]);(void)close_fd(p,&in[1]);(void)close_fd(p,&out[0]);(void)close_fd(p,&out[1]);(void)close_fd(p,&err[0]);(void)close_fd(p,&err[1]);
    if(p->pid>0&&!terminate_child(p)){
        *owner=p;vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source child cleanup uncertain");return VR_SOURCE_PROCESS_HELD;
    }
    if(p->child_pidfd_proven)(void)close_fd(p,&p->pidfd);
    if(p->close_uncertain||p->mask_uncertain||p->pidfd>=0||(p->child_started&&(!p->reaped||!p->child_pidfd_proven))){
        *owner=p;vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source descriptor or child cleanup uncertain");return VR_SOURCE_PROCESS_HELD;
    }
    p->cleanup_verified=p->child_started&&p->child_pidfd_proven&&p->reaped&&p->pid==0&&p->pidfd<0;
    if(held||!live(cancel)||!p->cleanup_verified){
        process_free(p);vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source process result held");return VR_SOURCE_PROCESS_HELD;
    }
    p->delivery.kind=VR_SOURCE_PROVIDER_FLAT;p->delivery.body=p->body;
    if(!p->delivery.transfer_completed){
        /* Only an exact reaped/closed timeout or overflow is an ordinary
         * incomplete failure. No partial body reaches the receipt. */
        vr_crypto_clear(p->body,p->delivery.body_length);p->delivery.body_length=0;p->delivery.body=NULL;
    }
    unsigned char empty=0;
    if(!vr_crypto_sha256(p->delivery.body?p->delivery.body:&empty,p->delivery.body_length,p->body_sha256)){
        process_free(p);vr_error_set(e,VR_ERROR_INTERNAL,"synthetic source body proof unavailable");return VR_SOURCE_PROCESS_HELD;
    }
    p->outcome=failed?VR_SOURCE_PROCESS_FAILED:VR_SOURCE_PROCESS_READY;
    *owner=p;vr_error_clear(e);return p->outcome;
#endif
}
bool vr_youtube_source_process_clear(vr_youtube_source_process **owner,vr_error *e){
    if(!owner||!*owner)return true;
#if defined(VR_SOURCE_PROCESS_ENABLED)
    vr_youtube_source_process *p=*owner;
    if(p->producer_pid!=getpid()||!pthread_equal(p->producer_thread,pthread_self())||
       !terminate_child(p)){vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source child cleanup uncertain");return false;}
    if(p->child_pidfd_proven)(void)close_fd(p,&p->pidfd);
    if(p->close_uncertain||p->mask_uncertain||p->application_uncertain||p->pidfd>=0||(p->child_started&&(!p->reaped||!p->child_pidfd_proven))){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic source cleanup evidence retained");return false;
    }
#else
    (void)e;
#endif
    process_free(*owner);*owner=NULL;return true;
}
#if defined(VR_SOURCE_PROCESS_ENABLED)
static bool process_delivery_proven(vr_youtube_source_process *p,vr_youtube_subscription_due *claim,
    vr_youtube_subscription_phase phase,uint64_t sequence,const atomic_bool *cancel){
    if(!p||p->delivery_taken||p->claim!=claim||p->phase!=phase||p->sequence!=sequence||p->cancel!=cancel||
       !live(cancel)||p->producer_pid!=getpid()||!pthread_equal(p->producer_thread,pthread_self())||
       !p->child_started||!p->child_pidfd_proven||p->started_pid<=0||p->started_pidfd<3||!p->reaped||!p->cleanup_verified||p->pid!=0||p->pidfd>=0||
       p->close_uncertain||p->mask_uncertain||p->application_uncertain||!sole_reaper(p)||
       (p->outcome!=VR_SOURCE_PROCESS_READY&&p->outcome!=VR_SOURCE_PROCESS_FAILED))return false;
    vr_youtube_subscription_intent intent;
    if(!vr_youtube_subscription_view(claim,&intent)||intent.phase!=phase||p->delivery.kind!=VR_SOURCE_PROVIDER_FLAT||
       p->delivery.http_status||p->delivery.body_length>SOURCE_STDOUT_MAX)return false;
    if(p->delivery.transfer_completed){
        if(!WIFEXITED(p->wait_status)||WEXITSTATUS(p->wait_status)!=p->delivery.process_exit_code||
           p->delivery.process_exit_code==125||p->delivery.process_exit_code==126||
           (p->outcome==VR_SOURCE_PROCESS_READY)!=(p->delivery.process_exit_code==0)||
           p->delivery.body!=p->body)return false;
    }else if(p->outcome!=VR_SOURCE_PROCESS_FAILED||p->delivery.process_exit_code||p->delivery.body||p->delivery.body_length)return false;
    unsigned char empty=0,hash[32];
    return vr_crypto_sha256(p->delivery.body?p->delivery.body:&empty,p->delivery.body_length,hash)&&
        vr_crypto_constant_time_equal(hash,p->body_sha256,sizeof(hash));
}
#endif
bool vr_youtube_source_process_transfer_draft(vr_youtube_source_process **from,
    vr_youtube_subscription_due *claim,vr_youtube_subscription_phase phase,uint64_t sequence,
    const atomic_bool *cancel,vr_youtube_source_process **retained,
    vr_source_provider_delivery *delivery,unsigned char hash[32],vr_error *e){
#if !defined(VR_SOURCE_PROCESS_ENABLED)
    (void)from;(void)claim;(void)phase;(void)sequence;(void)cancel;(void)retained;(void)delivery;(void)hash;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic process transfer disabled");return false;
#else
    if(!from||!*from||!retained||*retained||!delivery||!hash||!cancel||
       !process_delivery_proven(*from,claim,phase,sequence,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic process receipt ownership held");return false;
    }
    vr_youtube_source_process *p=*from;p->delivery_taken=true;*from=NULL;*retained=p;
    *delivery=p->delivery;memcpy(hash,p->body_sha256,32U);return true;
#endif
}
bool vr_youtube_source_process_apply(vr_youtube_source_process **owner,
    vr_youtube_subscription_due *claim,const atomic_bool *cancel,vr_source_provider_outcome *out,vr_error *e){
#if !defined(VR_SOURCE_PROCESS_ENABLED)
    (void)owner;(void)claim;(void)cancel;if(out)*out=VR_SOURCE_PROVIDER_HELD;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic YouTube source process gate disabled");return false;
#else
    if(!owner||!*owner||!claim||!out||!e||!process_delivery_proven(*owner,claim,(*owner)->phase,(*owner)->sequence,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic process result ownership held");return false;
    }
    vr_youtube_source_process *p=*owner;p->delivery_taken=true;
    bool applied=vr_youtube_subscription_provider_event(claim,p->phase,&p->delivery,cancel,out,e);
    if(!applied){p->application_uncertain=true;return false;} /* do not erase consumed evidence */
    *owner=NULL;process_free(p);return true;
#endif
}
