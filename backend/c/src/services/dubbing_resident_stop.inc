/* Private B203 stop-only source, after B193 observe. No issuer or caller,
 * not a yd_operator binding. No spawn, reap, PID/group signal or unlink. */
#include <sys/syscall.h>
typedef enum {
    YD_STOP_HELD=0, YD_STOP_EXIT_CLEAR, YD_STOP_EXIT_RESIDUE, YD_STOP_EXIT_UNCERTAIN
} yd_stop_outcome;
typedef struct {
    yd_stop_outcome outcome;
    bool term_attempted,term_accepted,kill_attempted,kill_accepted,exit_observed;
} yd_stop_receipt;
/* The future producer must bind the exact prior observation and immutable
 * owner scope while both locks and producer admission remain held. B193
 * result alone does not authorize a signal. No constructor or setter. */
typedef struct {
    const yd_observe_scope *owner;
    const yd_resident *observation;
    bool socket_absent;
    struct stat socket_stamp;
    atomic_flag consumed; /* never reissue this owner scope after uncertainty */
} yd_stop_scope;
static yd_stop_scope yd_stop_marker={.consumed=ATOMIC_FLAG_INIT};

typedef enum {STOP_POLL_LIVE,STOP_POLL_EXITED,STOP_POLL_UNKNOWN} stop_poll;
static bool stop_fresh(const yd_stop_receipt *r){
    return r&&r->outcome==YD_STOP_HELD&&!r->term_attempted&&!r->term_accepted&&
        !r->kill_attempted&&!r->kill_accepted&&!r->exit_observed;
}
static bool stop_scope_valid(const yd_stop_scope *scope,int dir,const yd_paths *p,const yd_resident *seen){
    if(scope!=&yd_stop_marker||scope->owner!=&yd_observe_marker||scope->observation!=seen||!seen||
       !obs_scope(scope->owner,dir,p))return false;
    const yd_observe_scope *s=scope->owner;
    return (seen->state==YD_WARMING||seen->state==YD_READY||seen->state==YD_IDLE_RELEASED)&&
        seen->pid>=2&&seen->pid==s->pid&&seen->start_ticks==s->start_ticks&&seen->start_ticks!=0U&&
        seen->pidfd>=0&&s->pidfd>=0&&seen->pidfd!=s->pidfd&&
        ((seen->state==YD_WARMING)==scope->socket_absent);
}
/* fd type, not numeric PID lookup. The true identity comes from the
 * unminted producer's exact retained fd plus B193 prior observation. */
static bool stop_fd_type(int procroot,int fd){
    if(fd<0)return false;int flags=fcntl(fd,F_GETFD);
    if(flags<0||!(flags&FD_CLOEXEC))return false;
    char rel[64],link[64];int length=snprintf(rel,sizeof(rel),"self/fd/%d",fd);
    if(length<=0||(size_t)length>=sizeof(rel))return false;
    ssize_t n=readlinkat(procroot,rel,link,sizeof(link));
    return n==(ssize_t)(sizeof("anon_inode:[pidfd]")-1U)&&!memcmp(link,"anon_inode:[pidfd]",(size_t)n);
}
static stop_poll stop_poll_owned(int fd,int timeout){
    struct pollfd p={.fd=fd,.events=POLLIN};int n=poll(&p,1,timeout);
    if(n<0||(n>0&&(p.revents&(POLLERR|POLLNVAL))))return STOP_POLL_UNKNOWN;
    if(n==0)return STOP_POLL_LIVE;
    return p.revents&POLLIN?STOP_POLL_EXITED:STOP_POLL_UNKNOWN;
}
static bool stop_all_exited(int procroot,const yd_observe_scope *owner,const yd_resident *seen,int fd){
    return stop_fd_type(procroot,owner->pidfd)&&stop_fd_type(procroot,seen->pidfd)&&stop_fd_type(procroot,fd)&&
        stop_poll_owned(owner->pidfd,0)==STOP_POLL_EXITED&&stop_poll_owned(seen->pidfd,0)==STOP_POLL_EXITED&&
        stop_poll_owned(fd,0)==STOP_POLL_EXITED;
}
static bool stop_before_socket(int dir,const yd_stop_scope *scope,bool escalation){
    const yd_observe_scope *s=scope->owner;
    /* A previously owned socket can disappear during TERM. A new or
     * changed socket is always held; never connect/ping after stop starts. */
    if(obs_absent(dir,YD_SOCKET_FILE))return scope->socket_absent||escalation;
    return !scope->socket_absent&&obs_socket_same(dir,s,&scope->socket_stamp);
}
static bool stop_before_signal(const yd_stop_scope *scope,int dir,const yd_paths *p,const yd_resident *seen,
    int procroot,int proc,int fd,bool escalation,const atomic_bool *cancel,int64_t end){
    const yd_observe_scope *s=scope->owner;
    return obs_active(cancel,end)&&stop_scope_valid(scope,dir,p,seen)&&
        obs_file_receipts(procroot,dir,s,cancel,end)&&stop_before_socket(dir,scope,escalation)&&
        obs_pidfd(procroot,s->pidfd,s->pid,cancel,end)&&obs_pidfd(procroot,seen->pidfd,s->pid,cancel,end)&&
        obs_identity(procroot,proc,fd,s,cancel,end)&&stop_scope_valid(scope,dir,p,seen)&&
        stop_before_socket(dir,scope,escalation)&&obs_pidfd(procroot,fd,s->pid,cancel,end);
}
/* Keep the full original 5s TERM grace before deciding escalation.
 * Cancellation or uncertain poll never qualifies escalation. */
typedef enum {STOP_WAIT_GRACE,STOP_WAIT_EXIT,STOP_WAIT_HELD} stop_wait;
static stop_wait stop_wait_phase(int fd,const atomic_bool *cancel,int64_t grace_end,int64_t outer_end){
    for(;;){
        stop_poll q=stop_poll_owned(fd,0);
        if(q==STOP_POLL_EXITED)return STOP_WAIT_EXIT;
        if(q==STOP_POLL_UNKNOWN)return STOP_WAIT_HELD;
        int64_t now=ms_now();if(now<0||!cancel||atomic_load(cancel)||now>=outer_end)return STOP_WAIT_HELD;
        if(now>=grace_end)return STOP_WAIT_GRACE;
        int64_t remaining=grace_end-now;if(outer_end-now<remaining)remaining=outer_end-now;
        q=stop_poll_owned(fd,remaining>100?100:(int)remaining);
        if(q==STOP_POLL_EXITED)return STOP_WAIT_EXIT;
        if(q==STOP_POLL_UNKNOWN)return STOP_WAIT_HELD;
    }
}
typedef enum {STOP_ARTIFACT_ABSENT,STOP_ARTIFACT_OWNED,STOP_ARTIFACT_UNKNOWN} stop_artifact;
static stop_artifact stop_artifact_named(int dir,const char *name,const struct stat *expected){
    if(obs_absent(dir,name))return STOP_ARTIFACT_ABSENT;
    return obs_named_stamp(dir,name,expected)?STOP_ARTIFACT_OWNED:STOP_ARTIFACT_UNKNOWN;
}
static stop_artifact stop_artifact_socket(int dir,const yd_stop_scope *scope){
    if(obs_absent(dir,YD_SOCKET_FILE))return STOP_ARTIFACT_ABSENT;
    return !scope->socket_absent&&obs_socket_same(dir,scope->owner,&scope->socket_stamp)?
        STOP_ARTIFACT_OWNED:STOP_ARTIFACT_UNKNOWN;
}
static yd_stop_outcome stop_residue(const yd_stop_scope *scope,int dir,const yd_paths *p,const yd_resident *seen,
    const atomic_bool *cancel,int64_t end){
    const yd_observe_scope *s=scope->owner;
    if(!obs_active(cancel,end)||!stop_scope_valid(scope,dir,p,seen))return YD_STOP_EXIT_UNCERTAIN;
    stop_artifact pid=stop_artifact_named(dir,YD_PID_FILE,&s->pid_stamp),
        launch=stop_artifact_named(dir,YD_LAUNCH_FILE,&s->launch_stamp),socket=stop_artifact_socket(dir,scope);
    if(pid==STOP_ARTIFACT_UNKNOWN||launch==STOP_ARTIFACT_UNKNOWN||socket==STOP_ARTIFACT_UNKNOWN||
       !obs_active(cancel,end)||!stop_scope_valid(scope,dir,p,seen)||pid!=stop_artifact_named(dir,YD_PID_FILE,&s->pid_stamp)||
       launch!=stop_artifact_named(dir,YD_LAUNCH_FILE,&s->launch_stamp)||socket!=stop_artifact_socket(dir,scope)||
       !obs_active(cancel,end))
        return YD_STOP_EXIT_UNCERTAIN;
    return pid==STOP_ARTIFACT_ABSENT&&launch==STOP_ARTIFACT_ABSENT&&socket==STOP_ARTIFACT_ABSENT?
        YD_STOP_EXIT_CLEAR:YD_STOP_EXIT_RESIDUE;
}
/* Only private exact retained owner authority after actual qualification.
 * One TERM, at most one KILL. No numeric signal, retry after uncertainty,
 * stale removal, reaping, or state mutation of prior observation. */
static yd_stop_outcome yd_stop_owned(const yd_stop_scope *scope,int dir,const yd_paths *p,const yd_resident *seen,
    const atomic_bool *cancel,int64_t deadline_ms,yd_stop_receipt *out){
    if(!stop_fresh(out)||!cancel||atomic_load(cancel)||scope!=&yd_stop_marker)return YD_STOP_HELD;
    int64_t now=ms_now();if(now<0||now>INT64_MAX-12000||deadline_ms<=now)return YD_STOP_HELD;
    int64_t outer_end=deadline_ms<now+12000?deadline_ms:now+12000;
    if(!stop_scope_valid(scope,dir,p,seen)||!obs_active(cancel,outer_end)||
       atomic_flag_test_and_set(&yd_stop_marker.consumed))return YD_STOP_HELD;
    const yd_observe_scope *s=scope->owner;
    yd_stop_receipt result={0};
    int root=open("/proc",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC),proc=-1,fd=-1;struct statfs fs;
    if(root<0||fstatfs(root,&fs)||fs.f_type!=PROC_SUPER_MAGIC||
       !stop_fd_type(root,s->pidfd)||!stop_fd_type(root,seen->pidfd))goto finish;
    fd=fcntl(s->pidfd,F_DUPFD_CLOEXEC,3);if(fd<0||!stop_fd_type(root,fd))goto finish;
    /* Already-exited receipt remains exact retained kernel identity and
     * never requires reacquiring a numeric PID or a new signal. */
    if(stop_all_exited(root,s,seen,fd))goto exited;
    if(stop_poll_owned(fd,0)!=STOP_POLL_LIVE||
       stop_poll_owned(s->pidfd,0)!=STOP_POLL_LIVE||stop_poll_owned(seen->pidfd,0)!=STOP_POLL_LIVE)goto finish;
    char name[32];(void)snprintf(name,sizeof(name),"%ld",(long)s->pid);
    proc=openat(root,name,O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(proc<0)goto finish;
    for(unsigned phase=0;phase<2U;++phase){
        now=ms_now();if(now<0||now>=outer_end||outer_end-now<5000||!obs_active(cancel,outer_end))goto finish;
        int64_t verify_end=outer_end-now<400?outer_end:now+400;
        if(!stop_before_signal(scope,dir,p,seen,root,proc,fd,phase!=0U,cancel,verify_end)){
            if(stop_all_exited(root,s,seen,fd))goto exited;
            goto finish;
        }
        now=ms_now();if(now<0||now>=outer_end||outer_end-now<5000||!obs_active(cancel,outer_end))goto finish;
        if(stop_all_exited(root,s,seen,fd))goto exited;
        /* Last exact scope and alive retained descriptor check. Any race
         * after this can only affect that same kernel task, not reused PID. */
        if(!stop_scope_valid(scope,dir,p,seen)||!stop_before_socket(dir,scope,phase!=0U)||
           stop_poll_owned(fd,0)!=STOP_POLL_LIVE||!obs_active(cancel,outer_end))goto finish;
        if(phase==0U)result.term_attempted=true;else result.kill_attempted=true;
        long rc=syscall(SYS_pidfd_send_signal,fd,phase==0U?SIGTERM:SIGKILL,NULL,0);
        if(rc!=0){
            /* Includes EINTR/ESRCH. Never retry or escalate uncertainty.
             * Positive exit on all retained handles is the only exception. */
            if(stop_all_exited(root,s,seen,fd))goto exited;
            goto finish;
        }
        if(phase==0U)result.term_accepted=true;else result.kill_accepted=true;
        now=ms_now();if(now<0||now>INT64_MAX-5000||now>=outer_end||outer_end-now<5000){
            if(stop_all_exited(root,s,seen,fd))goto exited;
            goto finish;
        }
        stop_wait wait=stop_wait_phase(fd,cancel,now+5000,outer_end);
        if(wait==STOP_WAIT_EXIT){if(stop_all_exited(root,s,seen,fd))goto exited;goto finish;}
        if(wait!=STOP_WAIT_GRACE||phase!=0U)goto finish;
    }
    goto finish;
exited:
    result.exit_observed=true;
    /* Residue is only evidence, never permission to unlink. A different
     * socket/receipt is uncertain; known residue is still held, not ABSENT. */
    result.outcome=stop_residue(scope,dir,p,seen,cancel,outer_end);
finish:
    /* Preserve original owner/evidence descriptors, close only our new
     * observations once. Close uncertainty downgrades result, not facts
     * about previously accepted signals or actually observed exit. */
    if(proc>=0&&close(proc)!=0)result.outcome=YD_STOP_HELD;
    if(root>=0&&close(root)!=0)result.outcome=YD_STOP_HELD;
    if(fd>=0&&close(fd)!=0)result.outcome=YD_STOP_HELD;
    *out=result;return result.outcome;
}
