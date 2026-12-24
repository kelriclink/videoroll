#define _GNU_SOURCE
#include "videoroll/system_resource_kernel_fd.h"
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#define COMPONENT_CAP 255U
/* Linux proc root inode is fixed to PROC_ROOT_INO (1); reject a bind of
 * a proc subdirectory as the proc root even when f_type matches. */
#define PROC_ROOT_INO 1U
struct vr_resource_kernel_fd {
    int fd;
    long magic;
    uint64_t mount;
    uint64_t inode;
    vr_resource_kernel_type type;
    vr_resource_kernel_root origin;
    bool root_handle;
};

static int guarded_open(int parent,const char *name,int flags,uint64_t resolve){
#ifdef SYS_openat2
    struct open_how how={.flags=(uint64_t)(unsigned int)flags,.resolve=resolve};
    /* Linux returns an fd representable as int or -1. */
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
#else
    (void)parent;(void)name;(void)flags;(void)resolve;
    return -1;
#endif
}
static bool magic_is_cgroup(long magic){
    return magic==(long)CGROUP_SUPER_MAGIC||magic==(long)CGROUP2_SUPER_MAGIC;
}
/* No path lookup during identity check. Pin mount through the owned FD:
 * ordinary STATX_MNT_ID cannot be recycled while its mount is referenced.
 */
static bool identity(int fd,vr_resource_kernel_type type,long *magic,uint64_t *mount,uint64_t *inode,bool require_mount_root){
    struct statfs fs;
    struct statx st;
    if(fd<0||fstatfs(fd,&fs)||statx(fd,"",AT_EMPTY_PATH|AT_STATX_DONT_SYNC,
           STATX_TYPE|STATX_INO|STATX_MNT_ID,&st))return false;
    const unsigned int mask=STATX_TYPE|STATX_INO|STATX_MNT_ID;
    if((st.stx_mask&mask)!=mask||!st.stx_mnt_id||!st.stx_ino)return false;
    if(require_mount_root&&(!(st.stx_attributes_mask&STATX_ATTR_MOUNT_ROOT)||
        !(st.stx_attributes&STATX_ATTR_MOUNT_ROOT)))return false;
    if(type==VR_RESOURCE_KERNEL_DIRECTORY?!S_ISDIR(st.stx_mode):
       type==VR_RESOURCE_KERNEL_REGULAR?!S_ISREG(st.stx_mode):true)return false;
    *magic=fs.f_type;*mount=st.stx_mnt_id;*inode=st.stx_ino;return true;
}
static bool still_pinned(const vr_resource_kernel_fd *h,vr_resource_kernel_type type){
    long magic;uint64_t mount,ino;
    return h&&h->type==type&&identity(h->fd,type,&magic,&mount,&ino,false)&&
        magic==h->magic&&mount==h->mount&&ino==h->inode;
}
static vr_resource_kernel_fd *own(int fd,long magic,uint64_t mount,uint64_t ino,
    vr_resource_kernel_type type,vr_resource_kernel_root origin,bool root_handle){
    vr_resource_kernel_fd *h=malloc(sizeof(*h));
    if(!h){close(fd);return NULL;}
    *h=(vr_resource_kernel_fd){.fd=fd,.magic=magic,.mount=mount,.inode=ino,.type=type,.origin=origin,.root_handle=root_handle};
    return h;
}
static bool own_proc_pid(int fd,char expected[32]){
    int n=snprintf(expected,32,"%ld",(long)getpid());
    if(n<=0||n>=32)return false;
    char actual[32];
    ssize_t seen=readlinkat(fd,"self",actual,sizeof(actual));
    return seen==(ssize_t)n&&!memcmp(actual,expected,(size_t)n);
}
vr_resource_kernel_fd *vr_resource_kernel_root_open(vr_resource_kernel_root which){
    const char *path;
    switch(which){
    case VR_RESOURCE_PROC_ROOT:path="/proc";break;
    case VR_RESOURCE_CGROUP_ROOT:path="/sys/fs/cgroup";break;
    case VR_RESOURCE_CGROUP_V1_CPU:path="/sys/fs/cgroup/cpu";break;
    case VR_RESOURCE_CGROUP_V1_CPUACCT:path="/sys/fs/cgroup/cpu,cpuacct";break;
    case VR_RESOURCE_CGROUP_V1_MEMORY:path="/sys/fs/cgroup/memory";break;
    default:return NULL;
    }
    /* A fixed absolute kernel root necessarily crosses its mount boundary.
     * Only this root open permits that; no symlink traversal anywhere.
     */
    int fd=guarded_open(AT_FDCWD,path,O_PATH|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW,
        RESOLVE_NO_MAGICLINKS|RESOLVE_NO_SYMLINKS);
    if(fd<0)return NULL;
    long magic;uint64_t mount,ino;
    char pid[32];
    bool valid=identity(fd,VR_RESOURCE_KERNEL_DIRECTORY,&magic,&mount,&ino,true);
    if(valid){
        if(which==VR_RESOURCE_PROC_ROOT)
            valid=magic==(long)PROC_SUPER_MAGIC&&ino==PROC_ROOT_INO&&own_proc_pid(fd,pid);
        else if(which==VR_RESOURCE_CGROUP_ROOT)valid=magic_is_cgroup(magic);
        else valid=magic==(long)CGROUP_SUPER_MAGIC;
    }
    if(!valid){close(fd);return NULL;}
    return own(fd,magic,mount,ino,VR_RESOURCE_KERNEL_DIRECTORY,which,true);
}
static bool component_ok(const char *name){
    if(!name)return false;
    size_t n=strnlen(name,COMPONENT_CAP+1U);
    return n&&n<=COMPONENT_CAP&&strcmp(name,".")&&strcmp(name,"..")&&!memchr(name,'/',n);
}
vr_resource_kernel_fd *vr_resource_kernel_child(const vr_resource_kernel_fd *parent,
    const char *component,vr_resource_kernel_type type){
    if(!component_ok(component)||!still_pinned(parent,VR_RESOURCE_KERNEL_DIRECTORY))return NULL;
    int flags=O_CLOEXEC|O_NOFOLLOW;
    if(type==VR_RESOURCE_KERNEL_DIRECTORY)flags|=O_PATH|O_DIRECTORY;
    else if(type==VR_RESOURCE_KERNEL_REGULAR)flags|=O_RDONLY|O_NONBLOCK;
    else return NULL;
    int fd=guarded_open(parent->fd,component,flags,
        RESOLVE_BENEATH|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_SYMLINKS|RESOLVE_NO_XDEV);
    if(fd<0)return NULL;
    long magic;uint64_t mount,ino;
    if(!identity(fd,type,&magic,&mount,&ino,false)||magic!=parent->magic||mount!=parent->mount){
        close(fd);return NULL;
    }
    return own(fd,magic,mount,ino,type,parent->origin,false);
}
static bool proc_root_pid(const vr_resource_kernel_fd *proc,char pid[32]){
    return proc&&proc->root_handle&&proc->origin==VR_RESOURCE_PROC_ROOT&&
        still_pinned(proc,VR_RESOURCE_KERNEL_DIRECTORY)&&proc->magic==(long)PROC_SUPER_MAGIC&&
        proc->inode==PROC_ROOT_INO&&own_proc_pid(proc->fd,pid);
}
bool vr_resource_kernel_is_proc_root(const vr_resource_kernel_fd *proc){
    char pid[32];return proc_root_pid(proc,pid);
}
bool vr_resource_kernel_is_cgroup2_root(const vr_resource_kernel_fd *cg){
    return cg&&cg->root_handle&&cg->origin==VR_RESOURCE_CGROUP_ROOT&&
        still_pinned(cg,VR_RESOURCE_KERNEL_DIRECTORY)&&cg->magic==(long)CGROUP2_SUPER_MAGIC;
}
vr_resource_kernel_fd *vr_resource_kernel_proc_process(const vr_resource_kernel_fd *proc){
    char pid[32];
    if(!proc_root_pid(proc,pid))return NULL;
    return vr_resource_kernel_child(proc,pid,VR_RESOURCE_KERNEL_DIRECTORY);
}
int vr_resource_kernel_borrow(const vr_resource_kernel_fd *h){return h?h->fd:-1;}
void vr_resource_kernel_close(vr_resource_kernel_fd *h){if(h){close(h->fd);free(h);}}
