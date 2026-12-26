#define _GNU_SOURCE
#include "videoroll/model_fs_domain.h"
#include "model_fs_domain_private.h"
#if defined(VR_WITH_MANAGED_MODEL_DOMAIN) && VR_WITH_MANAGED_MODEL_DOMAIN == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/magic.h>
#include <linux/nsfs.h>
#include <linux/openat2.h>
#include <linux/sched.h>
#include <poll.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/file.h>
#define LOCK_LEAF ".vr-model-writer.lock"
struct vr_model_fs_domain {
    int fd[VR_MODEL_DOMAIN_RIGHTS],parent_pidfd;
    pid_t child,parent;
    uid_t uid;gid_t gid;
    vr_model_domain_kind kind;
    atomic_bool poisoned;
    /* Historical evidence only: Linux close is never retried by number. */
    atomic_uint_fast64_t first_close_failure;
    struct stat identity[VR_MODEL_DOMAIN_RIGHTS],proc_identity;
    uint64_t proc_mount_id;
    char configured[VR_MODEL_DOMAIN_ROOT_MAX+1U],leaf[256],parent_path[VR_MODEL_DOMAIN_ROOT_MAX+1U];
    vr_model_fs_root_proof proof;
};
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||
       t.tv_sec<0||t.tv_nsec<0||t.tv_nsec>=1000000000L||
       (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool live(int64_t deadline,const atomic_bool *cancel){
    int64_t n=now_ms();return n>=0&&n<deadline&&(!cancel||!atomic_load(cancel));
}
static void close_failure(vr_model_fs_domain *d,int fd,int err){
    uint_fast64_t zero=0;
    uint_fast64_t stamp=((uint_fast64_t)(uint32_t)fd<<32)|(uint32_t)(err?err:EIO);
    (void)atomic_compare_exchange_strong(&d->first_close_failure,&zero,stamp);
    atomic_store(&d->poisoned,true);
}
static bool close_once(vr_model_fs_domain *d,int *fd){
    if(*fd<0)return true;
    int v=*fd;*fd=-1;
    if(close(v)==0)return true;
    close_failure(d,v,errno);return false;
}
static bool same(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool mount_id(int fd,uint64_t expect){
    struct statx st={0};
    return !statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&st)&&
        (st.stx_mask&STATX_MNT_ID)&&st.stx_mnt_id==expect;
}
static bool identity_fd(int fd,const struct stat *st){
    struct stat actual;return fd>=0&&!fstat(fd,&actual)&&same(&actual,st);
}
static int open_guarded(int base,const char *path,uint64_t flags,bool noxdev){
#ifdef SYS_openat2
    struct open_how h={.flags=flags,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|
        (noxdev?RESOLVE_NO_XDEV:0U)};
    return (int)syscall(SYS_openat2,base,path,&h,sizeof(h));
#else
    (void)base;(void)path;(void)flags;(void)noxdev;errno=ENOSYS;return -1;
#endif
}
static bool named(vr_model_fs_domain *d,int base,const char *path,const struct stat *st,uint64_t mount,bool noxdev){
    int fd=open_guarded(base,path,O_PATH|O_NOFOLLOW|O_CLOEXEC,noxdev);
    if(fd<0)return false;
    bool ok=identity_fd(fd,st)&&mount_id(fd,mount);
    return close_once(d,&fd)&&ok;
}
static bool path_split(vr_model_fs_domain *d,const char *root){
    if(!root||root[0]!='/'||!root[1])return false;
    size_t n=strnlen(root,VR_MODEL_DOMAIN_ROOT_MAX+1U);
    if(n>VR_MODEL_DOMAIN_ROOT_MAX||root[n-1U]=='/')return false;
    size_t at=1U,last=1U;
    for(size_t i=1U;i<=n;i++){
        if(i<n&&root[i]!='/'){
            unsigned char c=(unsigned char)root[i];
            if(c<32U||c==127U||c=='\\')return false;continue;
        }
        size_t len=i-at;
        if(!len||len>255U||(len==1U&&root[at]=='.')||
           (len==2U&&!memcmp(root+at,"..",2U)))return false;
        last=at;at=i+1U;
    }
    memcpy(d->configured,root,n+1U);memcpy(d->leaf,root+last,n-last+1U);
    /* Relative to the slash descriptor when re-resolving the anchor. */
    if(last==1U)memcpy(d->parent_path,".",2U);
    else {memcpy(d->parent_path,root+1U,last-2U);d->parent_path[last-2U]=0;}
    return true;
}
static bool root_mode(const struct stat *st,uid_t uid,gid_t gid){
    return S_ISDIR(st->st_mode)&&st->st_uid==uid&&st->st_gid==gid&&(st->st_mode&07777U)==0700U;
}
static bool lock_mode(const struct stat *st,uid_t uid,gid_t gid){
    return S_ISREG(st->st_mode)&&st->st_uid==uid&&st->st_gid==gid&&st->st_nlink==1&&
       (st->st_mode&07777U)==0600U;
}
static bool readable_dir_fd(int fd){
    int flags=fcntl(fd,F_GETFL);return flags>=0&&!(flags&O_PATH)&&(flags&O_ACCMODE)==O_RDONLY;
}
static bool path_identity(vr_model_fs_domain *d){
    int slash=open("/",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(slash<0)return false;
    uint64_t m=d->proof.root_mount;
    bool ok=named(d,slash,d->parent_path,&d->identity[VR_MODEL_DOMAIN_ANCHOR],m,false)&&
        named(d,slash,d->configured+1U,&d->identity[VR_MODEL_DOMAIN_ROOT],m,false)&&
        named(d,d->fd[VR_MODEL_DOMAIN_ANCHOR],d->leaf,&d->identity[VR_MODEL_DOMAIN_ROOT],m,true)&&
        named(d,d->fd[VR_MODEL_DOMAIN_ROOT],LOCK_LEAF,&d->identity[VR_MODEL_DOMAIN_LOCK],m,true);
    return close_once(d,&slash)&&ok;
}
static bool process_identity(const vr_model_fs_domain *d){
    uid_t a,b,c;gid_t x,y,z;
    if(getpid()!=d->child||getppid()!=d->parent||getresuid(&a,&b,&c)||getresgid(&x,&y,&z)||
       !a||a!=d->uid||b!=a||c!=a||!x||x!=d->gid||y!=x||z!=x||
       getgroups(0,NULL)!=0||prctl(PR_GET_NO_NEW_PRIVS,0L,0L,0L,0L)!=1||
       prctl(PR_GET_DUMPABLE,0L,0L,0L,0L)!=0)return false;
#ifdef SYS_capget
    struct __user_cap_header_struct h={.version=_LINUX_CAPABILITY_VERSION_3,.pid=0};
    struct __user_cap_data_struct cap[2]={{0}};
    if(syscall(SYS_capget,&h,cap)!=0)return false;
    for(size_t i=0;i<2U;i++)if(cap[i].effective||cap[i].permitted||cap[i].inheritable)return false;
    bool last=false;
    for(unsigned i=0;i<1024U;i++){
        int bounded=prctl(PR_CAPBSET_READ,(unsigned long)i,0L,0L,0L);
        if(bounded<0){
            if(errno!=EINVAL||i<=(unsigned)CAP_LAST_CAP)return false;
            last=true;break;
        }
        if(bounded!=0||prctl(PR_CAP_AMBIENT,PR_CAP_AMBIENT_IS_SET,(unsigned long)i,0L,0L)!=0)
            return false;
    }
    if(!last)return false;
#else
    return false;
#endif
    struct pollfd p={.fd=d->parent_pidfd,.events=POLLIN};
    return d->parent_pidfd>=0&&poll(&p,1,0)==0;
}
/* Open actual procfs root, not a path spelling or shadow directory.
 * Resolve only numeric self task, with all components no-crossmount.
 * Authenticate procfs's self/thread-self links before using their exact
 * numeric equivalents. Only the final known namespace magic link is
 * intentionally followed; verify link identity before and after. */
static bool proc_link(int dir,const char *leaf,const char *expected,uint64_t mnt){
    struct statx before={0},after={0};
    if(statx(dir,leaf,AT_SYMLINK_NOFOLLOW,STATX_TYPE|STATX_INO|STATX_MNT_ID,&before)||
       (before.stx_mask&(STATX_TYPE|STATX_INO|STATX_MNT_ID))!=(STATX_TYPE|STATX_INO|STATX_MNT_ID)||
       (before.stx_mode&S_IFMT)!=S_IFLNK||before.stx_mnt_id!=mnt)return false;
    char value[96];ssize_t n=readlinkat(dir,leaf,value,sizeof(value));
    if(n<0||(size_t)n!=strlen(expected)||memcmp(value,expected,(size_t)n))return false;
    return !statx(dir,leaf,AT_SYMLINK_NOFOLLOW,STATX_TYPE|STATX_INO|STATX_MNT_ID,&after)&&
       (after.stx_mask&(STATX_TYPE|STATX_INO|STATX_MNT_ID))==(STATX_TYPE|STATX_INO|STATX_MNT_ID)&&
       after.stx_mnt_id==mnt&&after.stx_ino==before.stx_ino&&after.stx_mode==before.stx_mode;
}
static bool proc_mount(int fd,uint64_t mnt){
    struct statfs fs;
    return fd>=0&&!fstatfs(fd,&fs)&&(unsigned long)fs.f_type==(unsigned long)PROC_SUPER_MAGIC&&mount_id(fd,mnt);
}
static bool full_id_map(vr_model_fs_domain *d,int task,const char *leaf,uint64_t mnt){
    int fd=open_guarded(task,leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC,true);
    if(fd<0)return false;
    char text[128];ssize_t n=-1;bool ok=proc_mount(fd,mnt);
    if(ok)n=read(fd,text,sizeof(text));
    if(n<=0||(size_t)n>=sizeof(text))ok=false;
    if(ok){
        size_t at=0,end=(size_t)n;
        const uint64_t expected[]={0U,0U,UINT64_C(4294967295)};
        for(size_t i=0;i<3U&&ok;i++){
            while(at<end&&(text[at]==' '||text[at]=='\t'))++at;
            size_t start=at;uint64_t value=0;
            while(at<end&&text[at]>='0'&&text[at]<='9'){
                if(value>UINT64_C(4294967295)/10U){ok=false;break;}
                value=value*10U+(uint64_t)(text[at++]-'0');
                if(value>UINT64_C(4294967295)){ok=false;break;}
            }
            if(at==start||value!=expected[i])ok=false;
            if(i<2U&&(at==end||(text[at]!=' '&&text[at]!='\t')))ok=false;
        }
        while(at<end&&(text[at]==' '||text[at]=='\t'))++at;
        if(at+1U!=end||text[at]!='\n')ok=false;
        char extra;
        if(ok&&read(fd,&extra,1U)!=0)ok=false;
    }
    return close_once(d,&fd)&&ok;
}
static bool namespace_fd(int fd,const struct stat *st,int type){
    struct statfs fs;
    return fd>=0&&!fstatfs(fd,&fs)&&(unsigned long)fs.f_type==(unsigned long)NSFS_MAGIC&&
        ioctl(fd,NS_GET_NSTYPE)==type&&identity_fd(fd,st);
}
static bool namespace_current(vr_model_fs_domain *d,int nsdir,uint64_t mnt,int supplied,
    const struct stat *st,const char *leaf,int type){
    if(!namespace_fd(supplied,st,type))return false;
    char target[80];
    int n=snprintf(target,sizeof(target),"%s:[%llu]",leaf,(unsigned long long)st->st_ino);
    if(n<0||(size_t)n>=sizeof(target)||!proc_link(nsdir,leaf,target,mnt))return false;
    int cur=openat(nsdir,leaf,O_RDONLY|O_CLOEXEC);
    if(cur<0)return false;
    bool ok=namespace_fd(cur,st,type)&&proc_link(nsdir,leaf,target,mnt);
    return close_once(d,&cur)&&ok;
}
static bool namespaces(vr_model_fs_domain *d){
    struct stat *p=&d->identity[VR_MODEL_DOMAIN_SUPERVISOR_MOUNT_NS],
        *c=&d->identity[VR_MODEL_DOMAIN_CHILD_MOUNT_NS],
        *u=&d->identity[VR_MODEL_DOMAIN_USER_NS];
    int slash=-1,proc=-1,task=-1,ns=-1;bool ok=false;
    if(!namespace_fd(d->fd[VR_MODEL_DOMAIN_SUPERVISOR_MOUNT_NS],p,CLONE_NEWNS)||
       (p->st_dev==c->st_dev&&p->st_ino==c->st_ino))goto done;
    slash=open("/",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(slash<0)goto done;
    proc=open_guarded(slash,"proc",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,false);
    if(proc<0)goto done;
    struct stat st;struct statx x={0};
    if(fstat(proc,&st)||st.st_ino!=1U||st.st_uid!=0||!S_ISDIR(st.st_mode)||
       statx(proc,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&x)||
       !(x.stx_mask&STATX_MNT_ID)||!x.stx_mnt_id||!proc_mount(proc,x.stx_mnt_id))goto done;
    uint64_t mnt=x.stx_mnt_id;
    /* First check occurs during exclusive startup before the opaque
     * domain is returned. Later calls compare immutable exact proc pin. */
    if(!d->proc_mount_id){d->proc_mount_id=mnt;d->proc_identity=st;}
    else if(d->proc_mount_id!=mnt||!same(&d->proc_identity,&st))goto done;
    char self[32],thread[80];
    int a=snprintf(self,sizeof(self),"%ld",(long)getpid()),
        b=snprintf(thread,sizeof(thread),"%ld/task/%ld",(long)getpid(),(long)gettid());
    if(a<=0||(size_t)a>=sizeof(self)||b<=0||(size_t)b>=sizeof(thread)||
       !proc_link(proc,"self",self,mnt)||!proc_link(proc,"thread-self",thread,mnt))goto done;
    task=open_guarded(proc,thread,O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,true);
    if(!proc_mount(task,mnt))goto done;
    /* A local root peer in an unprivileged mapped user namespace is not
     * host deployment authority. Require full identity maps; a full map
     * granted by host root remains part of that trusted principal. */
    if(!full_id_map(d,task,"uid_map",mnt)||!full_id_map(d,task,"gid_map",mnt))goto done;
    ns=open_guarded(task,"ns",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,true);
    if(!proc_mount(ns,mnt))goto done;
    ok=namespace_current(d,ns,mnt,d->fd[VR_MODEL_DOMAIN_CHILD_MOUNT_NS],c,"mnt",CLONE_NEWNS)&&
       namespace_current(d,ns,mnt,d->fd[VR_MODEL_DOMAIN_USER_NS],u,"user",CLONE_NEWUSER);
done:
    if(!close_once(d,&ns))ok=false;
    if(!close_once(d,&task))ok=false;
    if(!close_once(d,&proc))ok=false;
    if(!close_once(d,&slash))ok=false;
    return ok;
}
static bool domain_check(vr_model_fs_domain *d){
    if(!d||atomic_load(&d->poisoned)||!process_identity(d)||!namespaces(d))return false;
    for(size_t i=0;i<VR_MODEL_DOMAIN_RIGHTS;i++)if(!identity_fd(d->fd[i],&d->identity[i]))return false;
    struct stat *a=&d->identity[VR_MODEL_DOMAIN_ANCHOR],*r=&d->identity[VR_MODEL_DOMAIN_ROOT],
        *l=&d->identity[VR_MODEL_DOMAIN_LOCK];
    struct stat lock_now;
    int lf=fcntl(d->fd[VR_MODEL_DOMAIN_LOCK],F_GETFL);
    uint64_t m=d->proof.root_mount;
    return readable_dir_fd(d->fd[VR_MODEL_DOMAIN_ANCHOR])&&readable_dir_fd(d->fd[VR_MODEL_DOMAIN_ROOT])&&
        lf>=0&&(lf&O_PATH)&&S_ISDIR(a->st_mode)&&a->st_uid==0&&!(a->st_mode&0022U)&&
        root_mode(r,d->uid,d->gid)&&lock_mode(l,d->uid,d->gid)&&
        !fstat(d->fd[VR_MODEL_DOMAIN_LOCK],&lock_now)&&lock_mode(&lock_now,d->uid,d->gid)&&
        mount_id(d->fd[VR_MODEL_DOMAIN_ANCHOR],m)&&mount_id(d->fd[VR_MODEL_DOMAIN_ROOT],m)&&
        mount_id(d->fd[VR_MODEL_DOMAIN_LOCK],m)&&path_identity(d)&&!atomic_load(&d->poisoned);
}
static bool peer_ok(int fd,pid_t parent){
    int type=0,domain=0;socklen_t n=sizeof(type);
    if(getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&n)||n!=sizeof(type)||type!=SOCK_SEQPACKET)return false;
    n=sizeof(domain);
    if(getsockopt(fd,SOL_SOCKET,SO_DOMAIN,&domain,&n)||n!=sizeof(domain)||domain!=AF_UNIX)return false;
    struct sockaddr_un address={0};n=sizeof(address);
    if(getsockname(fd,(struct sockaddr*)&address,&n)||address.sun_family!=AF_UNIX||n!=offsetof(struct sockaddr_un,sun_path))return false;
    n=sizeof(address);
    if(getpeername(fd,(struct sockaddr*)&address,&n)||address.sun_family!=AF_UNIX||n!=offsetof(struct sockaddr_un,sun_path))return false;
    struct ucred peer={0};n=sizeof(peer);
    return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&peer,&n)&&n==sizeof(peer)&&peer.uid==0&&peer.pid==parent;
}
static bool receive_offer(vr_model_fs_domain *d,int sock,pid_t parent,vr_model_domain_offer *offer,int fds[],
    int64_t deadline,const atomic_bool *cancel){
    int on=1;
#if defined(SO_PASSPIDFD) && defined(SCM_PIDFD)
    int off=0; socklen_t off_len=sizeof(off);
    if(setsockopt(sock,SOL_SOCKET,SO_PASSPIDFD,&off,sizeof(off))!=0||
       getsockopt(sock,SOL_SOCKET,SO_PASSPIDFD,&off,&off_len)!=0||off_len!=sizeof(off)||off!=0)
        return false;
#else
    return false; /* unknown fd-producing socket option: do not receive */
#endif
    if(setsockopt(sock,SOL_SOCKET,SO_PASSCRED,&on,sizeof(on))!=0)return false;
    /* Receiver owns a single packet; readiness never authorizes a
     * second request. Root supervisor enables PASSCRED before send. */
    while(live(deadline,cancel)){
        int64_t now=now_ms();if(now<0||now>=deadline)return false;
        int wait=deadline-now>20?20:(int)(deadline-now);
        struct pollfd p={.fd=sock,.events=POLLIN};int r=poll(&p,1,wait);
        if(r<0){if(errno==EINTR)continue;return false;}
        if(!r)continue;
        if(!(p.revents&POLLIN)||(p.revents&(POLLERR|POLLNVAL)))return false;
        break;
    }
    if(!live(deadline,cancel))return false;
    union {struct cmsghdr align;unsigned char bytes[CMSG_SPACE(sizeof(int)*VR_MODEL_DOMAIN_RIGHTS)+CMSG_SPACE(sizeof(struct ucred))+CMSG_SPACE(sizeof(int))];} control={0};
    struct iovec iov={.iov_base=offer,.iov_len=sizeof(*offer)};
    struct msghdr msg={.msg_iov=&iov,.msg_iovlen=1,.msg_control=control.bytes,.msg_controllen=sizeof(control.bytes)};
    ssize_t n=recvmsg(sock,&msg,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
    if(n<0)return false;
    size_t count=0;bool rights=false,credentials=false,ok=n==(ssize_t)sizeof(*offer)&&!(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC));
    for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)){
        size_t offset=(size_t)((unsigned char*)c-control.bytes);
        if(offset>msg.msg_controllen||c->cmsg_len<CMSG_LEN(0)||
           c->cmsg_len>msg.msg_controllen-offset){ok=false;break;}
        size_t bytes=c->cmsg_len-CMSG_LEN(0);
        if(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_RIGHTS){
            if(rights||bytes%sizeof(int)||bytes/sizeof(int)!=VR_MODEL_DOMAIN_RIGHTS)ok=false;
            rights=true;
            for(size_t i=0;i<bytes/sizeof(int);i++){
                int fd=-1;memcpy(&fd,CMSG_DATA(c)+i*sizeof(int),sizeof(fd));
                if(count<VR_MODEL_DOMAIN_RIGHTS)fds[count++]=fd;
                else {(void)close_once(d,&fd);ok=false;}
            }
        }else if(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_CREDENTIALS&&bytes==sizeof(struct ucred)){
            struct ucred u;memcpy(&u,CMSG_DATA(c),sizeof(u));
            if(credentials||u.uid!=0||u.pid!=parent)ok=false;
            credentials=true;
#if defined(SCM_PIDFD)
        }else if(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_PIDFD){
            /* Defense in depth: disabled above, but if the kernel does
             * supply a known pidfd, consume exactly that descriptor. */
            if(bytes==sizeof(int)){
                int fd=-1;memcpy(&fd,CMSG_DATA(c),sizeof(fd));(void)close_once(d,&fd);
            }
            ok=false;
#endif
        }else ok=false;
    }
    return ok&&rights&&credentials&&count==VR_MODEL_DOMAIN_RIGHTS&&live(deadline,cancel);
}
static bool offer_matches(vr_model_fs_domain *d,const vr_model_domain_offer *o){
    size_t n=strlen(d->configured);
    if(memcmp(o->magic,VR_MODEL_DOMAIN_MAGIC,sizeof(o->magic))||o->version!=1U||
       o->kind!=(uint32_t)d->kind||o->child_pid!=(uint32_t)d->child||o->supervisor_pid!=(uint32_t)d->parent||
       o->uid!=(uint32_t)d->uid||o->gid!=(uint32_t)d->gid||o->reserved||
       o->root_length!=n||memcmp(o->root,d->configured,n+1U))return false;
    for(size_t i=n+1U;i<sizeof(o->root);i++)if(o->root[i])return false;
    for(size_t i=0;i<sizeof(o->reserved_tail);i++)if(o->reserved_tail[i])return false;
    struct stat *a=&d->identity[VR_MODEL_DOMAIN_ANCHOR],*r=&d->identity[VR_MODEL_DOMAIN_ROOT],
        *l=&d->identity[VR_MODEL_DOMAIN_LOCK];
    if((uint64_t)a->st_dev!=o->anchor_dev||(uint64_t)a->st_ino!=o->anchor_ino||
       (uint64_t)r->st_dev!=o->root_dev||(uint64_t)r->st_ino!=o->root_ino||
       (uint64_t)l->st_dev!=o->lock_dev||(uint64_t)l->st_ino!=o->lock_ino||!o->root_mount)return false;
    d->proof=(vr_model_fs_root_proof){.anchor_fd=d->fd[VR_MODEL_DOMAIN_ANCHOR],
        .root_fd=d->fd[VR_MODEL_DOMAIN_ROOT],.root_leaf=d->leaf,.anchor_dev=o->anchor_dev,
        .anchor_ino=o->anchor_ino,.root_dev=o->root_dev,.root_ino=o->root_ino,.root_mount=o->root_mount,
        .lock_dev=o->lock_dev,.lock_ino=o->lock_ino,
        /* The root peer's authenticated dedicated-domain offer is the
         * deployment authority, not an application boolean supplied by
         * a request. Existing SH/EX primitive consumes that authority. */
        .exclusive_all_writers_and_active_model_users=true};
    return true;
}
/* Fail closed on any unfinished stage/quarantine. No orphan deletion or
 * adoption; absence is only a clean-start check, not a recovery journal. */
static bool clean_scan(vr_model_fs_domain *d,vr_model_fs_owner *owner,
    int64_t deadline,const atomic_bool *cancel){
    int root=d->fd[VR_MODEL_DOMAIN_ROOT];
    int fd=open_guarded(root,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,true);
    DIR *scan=fd>=0?fdopendir(fd):NULL;
    bool ok=scan!=NULL;
    if(!scan)(void)close_once(d,&fd);
    else{
        size_t count=0;
        for(;;){
            if(!live(deadline,cancel)||!domain_check(d)||++count>100000U||
               (owner&&vr_model_fs_verify(owner)!=VR_MODEL_FS_OK)){ok=false;break;}
            errno=0;struct dirent *e=readdir(scan);
            if(!e){if(errno)ok=false;break;}
            if((!strncmp(e->d_name,".vr-model-",sizeof(".vr-model-")-1U)&&strcmp(e->d_name,LOCK_LEAF))||
               !strncmp(e->d_name,".vr-del-",sizeof(".vr-del-")-1U)){ok=false;break;}
        }
        int scan_fd=dirfd(scan);
        if(closedir(scan)!=0){close_failure(d,scan_fd,errno);ok=false;}
    }
    return ok&&live(deadline,cancel)&&domain_check(d)&&
        (!owner||vr_model_fs_verify(owner)==VR_MODEL_FS_OK);
}
static bool clean_start(vr_model_fs_domain *d,int64_t deadline,const atomic_bool *cancel){
    int root=d->fd[VR_MODEL_DOMAIN_ROOT];
    int lock=open_guarded(root,LOCK_LEAF,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,true);
    if(lock<0)return false;
    bool ok=identity_fd(lock,&d->identity[VR_MODEL_DOMAIN_LOCK])&&mount_id(lock,d->proof.root_mount)&&
        flock(lock,LOCK_EX|LOCK_NB)==0;
    if(ok)ok=clean_scan(d,NULL,deadline,cancel);
    return close_once(d,&lock)&&ok&&live(deadline,cancel);
}
static bool dispose(vr_model_fs_domain *d){
    bool ok=true;
    for(size_t i=0;i<VR_MODEL_DOMAIN_RIGHTS;i++)if(!close_once(d,&d->fd[i]))ok=false;
    if(!close_once(d,&d->parent_pidfd))ok=false;
    return ok;
}
vr_model_fs_result vr_model_fs_domain_receive(int *socket_fd,vr_model_domain_kind kind,
    const char *root,int64_t deadline,const atomic_bool *cancel,vr_model_fs_domain **out){
    /* Validate ownership destinations and allocate the evidence holder
     * before taking the caller's socket. No lost descriptor on preflight. */
    if(!socket_fd||*socket_fd<0||!out||*out||
       (kind!=VR_MODEL_DOMAIN_WHISPER&&kind!=VR_MODEL_DOMAIN_EMBEDDING)||!live(deadline,cancel))
        return VR_MODEL_FS_HELD;
    vr_model_fs_domain *d=calloc(1,sizeof(*d));
    if(!d)return VR_MODEL_FS_NO_EFFECT;
    atomic_init(&d->poisoned,false);atomic_init(&d->first_close_failure,0);
    int sock=*socket_fd;*socket_fd=-1;
    vr_model_fs_result result=VR_MODEL_FS_HELD;
    d->parent_pidfd=-1;for(size_t i=0;i<VR_MODEL_DOMAIN_RIGHTS;i++)d->fd[i]=-1;
    d->child=getpid();d->parent=getppid();d->uid=geteuid();d->gid=getegid();d->kind=kind;
    if(d->parent<=1||!d->uid||!d->gid||!path_split(d,root)||!peer_ok(sock,d->parent)||
       fcntl(sock,F_SETFD,FD_CLOEXEC)!=0)goto done;
#ifdef SYS_pidfd_open
    d->parent_pidfd=(int)syscall(SYS_pidfd_open,d->parent,0);
#else
    goto done;
#endif
    if(!process_identity(d))goto done;
    vr_model_domain_offer offer={0};
    if(!receive_offer(d,sock,d->parent,&offer,d->fd,deadline,cancel))goto done;
    for(size_t i=0;i<VR_MODEL_DOMAIN_RIGHTS;i++)if(fstat(d->fd[i],&d->identity[i])!=0)goto done;
    if(!offer_matches(d,&offer)||!domain_check(d)||!clean_start(d,deadline,cancel)||!domain_check(d))
        goto done;
    result=VR_MODEL_FS_OK;
done:
    if(!close_once(d,&sock))result=VR_MODEL_FS_UNCERTAIN;
    if(atomic_load(&d->first_close_failure))result=VR_MODEL_FS_UNCERTAIN;
    if(result==VR_MODEL_FS_OK){*out=d;return result;}
    if(!dispose(d))result=VR_MODEL_FS_UNCERTAIN;
    if(result==VR_MODEL_FS_UNCERTAIN||atomic_load(&d->first_close_failure)){
        atomic_store(&d->poisoned,true);*out=d;return VR_MODEL_FS_UNCERTAIN;
    }
    free(d);return result;
}
vr_model_fs_result vr_model_fs_domain_verify(vr_model_fs_domain *d){
    if(!d)return VR_MODEL_FS_HELD;
    if(domain_check(d))return VR_MODEL_FS_OK;
    atomic_store(&d->poisoned,true);return VR_MODEL_FS_UNCERTAIN;
}
vr_model_fs_result vr_model_fs_domain_reader_acquire(vr_model_fs_domain *d,const char *name,
    int64_t deadline,const atomic_bool *cancel,vr_model_fs_reader **out){
    if(!out||*out||!live(deadline,cancel))return VR_MODEL_FS_HELD;
    vr_model_fs_result g=vr_model_fs_domain_verify(d);if(g!=VR_MODEL_FS_OK)return g;
    g=vr_model_fs_reader_acquire(&d->proof,d->configured,name,true,deadline,cancel,out);
    if(g==VR_MODEL_FS_UNCERTAIN||vr_model_fs_domain_verify(d)!=VR_MODEL_FS_OK){
        atomic_store(&d->poisoned,true);if(*out)vr_model_fs_reader_retain_uncertain(*out);
        return VR_MODEL_FS_UNCERTAIN;
    }
    return g;
}
void vr_model_fs_domain_retain_uncertain(vr_model_fs_domain *d){
    if(d)atomic_store(&d->poisoned,true);
}
vr_model_fs_result vr_model_fs_domain_whisper_root(vr_model_fs_domain *d,const char **root){
    if(!root||*root||!d||d->kind!=VR_MODEL_DOMAIN_WHISPER)return VR_MODEL_FS_HELD;
    vr_model_fs_result g=vr_model_fs_domain_verify(d);if(g!=VR_MODEL_FS_OK)return g;
    /* This private startup domain selected the immutable exact environment
     * root, not an HTTP body or a caller asserted generation. Dynamic
     * embedding settings require an independent settings owner. */
    const char *configured=getenv("SUBTITLE_WHISPER_MODEL_DIR");
    if(!configured)configured="/models/whisper";
    if(strnlen(configured,VR_MODEL_DOMAIN_ROOT_MAX+1U)>VR_MODEL_DOMAIN_ROOT_MAX||strcmp(configured,d->configured)){
        vr_model_fs_domain_retain_uncertain(d);return VR_MODEL_FS_UNCERTAIN;
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true")))return VR_MODEL_FS_HELD;
    *root=d->configured;return VR_MODEL_FS_OK;
}
vr_model_fs_result vr_model_fs_domain_embedding_root(vr_model_fs_domain *d,const char *expected,const char **root){
    if(!root||*root||!d||d->kind!=VR_MODEL_DOMAIN_EMBEDDING||!expected)return VR_MODEL_FS_HELD;
    vr_model_fs_result g=vr_model_fs_domain_verify(d);if(g!=VR_MODEL_FS_OK)return g;
    if(strnlen(expected,VR_MODEL_DOMAIN_ROOT_MAX+1U)>VR_MODEL_DOMAIN_ROOT_MAX||strcmp(expected,d->configured)){
        vr_model_fs_domain_retain_uncertain(d);return VR_MODEL_FS_UNCERTAIN;
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true")))return VR_MODEL_FS_HELD;
    *root=d->configured;return VR_MODEL_FS_OK;
}
static vr_model_fs_result selected_root(vr_model_fs_domain *d,const char *embedding,const char **root){
    return embedding?vr_model_fs_domain_embedding_root(d,embedding,root):vr_model_fs_domain_whisper_root(d,root);
}
static vr_model_fs_result writer_acquire(vr_model_fs_domain *d,const char *embedding_root,
    const char *name,int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **out,const char **root){
    if(!out||*out||!root||*root||!cancel||!live(deadline,cancel))return VR_MODEL_FS_HELD;
    const char *path=NULL;
    vr_model_fs_result g=selected_root(d,embedding_root,&path);if(g!=VR_MODEL_FS_OK)return g;
    g=vr_model_fs_acquire(&d->proof,name,true,deadline,cancel,out);
    if(g==VR_MODEL_FS_OK&&*out){
        const char *after=NULL;
        /* Recheck orphan prefixes under the actual held EX owner;
         * never take a second lock, nor adopt a prior journal. */
        if(selected_root(d,embedding_root,&after)!=VR_MODEL_FS_OK||!after||strcmp(path,after)||
           vr_model_fs_root_path_matches(*out,path,false)!=VR_MODEL_FS_OK||
           !clean_scan(d,*out,deadline,cancel))g=VR_MODEL_FS_UNCERTAIN;
        after=NULL;
        if(g==VR_MODEL_FS_OK&&(selected_root(d,embedding_root,&after)!=VR_MODEL_FS_OK||!after||
           strcmp(path,after)||!live(deadline,cancel)))g=VR_MODEL_FS_UNCERTAIN;
    }else if(g==VR_MODEL_FS_OK||*out)g=VR_MODEL_FS_UNCERTAIN;
    if(g==VR_MODEL_FS_UNCERTAIN){
        vr_model_fs_domain_retain_uncertain(d);
        if(*out)vr_model_fs_retain_uncertain(*out);
        return g;
    }
    if(g==VR_MODEL_FS_OK)*root=path;
    return g;
}
vr_model_fs_result vr_model_fs_domain_whisper_writer_acquire(vr_model_fs_domain *d,
    const char *name,int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **out,const char **root){
    return writer_acquire(d,NULL,name,deadline,cancel,out,root);
}
vr_model_fs_result vr_model_fs_domain_embedding_writer_acquire(vr_model_fs_domain *d,const char *expected,
    const char *name,int64_t deadline,const atomic_bool *cancel,vr_model_fs_owner **out,const char **root){
    if(!expected)return VR_MODEL_FS_HELD;
    return writer_acquire(d,expected,name,deadline,cancel,out,root);
}
vr_model_fs_result vr_model_fs_domain_close(vr_model_fs_domain **owned){
    if(!owned||!*owned)return VR_MODEL_FS_HELD;
    vr_model_fs_domain *d=*owned;
    if(vr_model_fs_domain_verify(d)!=VR_MODEL_FS_OK)return VR_MODEL_FS_UNCERTAIN;
    if(!dispose(d)){atomic_store(&d->poisoned,true);return VR_MODEL_FS_UNCERTAIN;}
    free(d);*owned=NULL;return VR_MODEL_FS_OK;
}
#else
vr_model_fs_result vr_model_fs_domain_receive(int *fd,vr_model_domain_kind k,const char *r,int64_t d,
    const atomic_bool *c,vr_model_fs_domain **o){
    (void)fd;(void)k;(void)r;(void)d;(void)c;(void)o;return VR_MODEL_FS_HELD;
}
vr_model_fs_result vr_model_fs_domain_verify(vr_model_fs_domain *d){(void)d;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_domain_reader_acquire(vr_model_fs_domain *d,const char *n,int64_t t,
    const atomic_bool *c,vr_model_fs_reader **o){(void)d;(void)n;(void)t;(void)c;(void)o;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_domain_close(vr_model_fs_domain **d){(void)d;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_domain_whisper_root(vr_model_fs_domain *d,const char **root){
    (void)d;(void)root;return VR_MODEL_FS_HELD;
}
vr_model_fs_result vr_model_fs_domain_whisper_writer_acquire(vr_model_fs_domain *d,const char *n,
    int64_t t,const atomic_bool *c,vr_model_fs_owner **o,const char **r){
    (void)d;(void)n;(void)t;(void)c;(void)o;(void)r;return VR_MODEL_FS_HELD;
}
vr_model_fs_result vr_model_fs_domain_embedding_root(vr_model_fs_domain *d,const char *e,const char **r){(void)d;(void)e;(void)r;return VR_MODEL_FS_HELD;}
vr_model_fs_result vr_model_fs_domain_embedding_writer_acquire(vr_model_fs_domain *d,const char *e,const char *n,
    int64_t t,const atomic_bool *c,vr_model_fs_owner **o,const char **r){
    (void)d;(void)e;(void)n;(void)t;(void)c;(void)o;(void)r;return VR_MODEL_FS_HELD;
}
void vr_model_fs_domain_retain_uncertain(vr_model_fs_domain *d){(void)d;}
#endif
