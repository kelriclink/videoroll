#define _GNU_SOURCE
#include "videoroll/system_resource_kernel_fd.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
/* No metric files read, no device/command/DB. Only root and child FD
 * admission in a fresh user, mount and PID namespace.
 */
static void different_ns(const char *path,const char *outside){
    char raw[128];ssize_t n=readlink(path,raw,sizeof(raw)-1U);assert(n>0);
    raw[n]=0;assert(strcmp(raw,outside));
}
static void require_child(const vr_resource_kernel_fd *p,const char *name,vr_resource_kernel_type type){
    vr_resource_kernel_fd *c=vr_resource_kernel_child(p,name,type);assert(c);
    int flags=fcntl(vr_resource_kernel_borrow(c),F_GETFD);assert(flags>=0&&(flags&FD_CLOEXEC));
    vr_resource_kernel_close(c);
}
static void reject_child(const vr_resource_kernel_fd *p,const char *name,vr_resource_kernel_type type){
    assert(!vr_resource_kernel_child(p,name,type));
}
static void reject_mount_child(const vr_resource_kernel_fd *process,const char *source,const char *target){
    assert(!mount(source,target,NULL,MS_BIND,NULL));
    reject_child(process,"status",VR_RESOURCE_KERNEL_REGULAR);
    assert(!umount2(target,MNT_DETACH));
    require_child(process,"status",VR_RESOURCE_KERNEL_REGULAR);
}
static void join(char *dst,size_t cap,const char *base,const char *name){
    int n=snprintf(dst,cap,"%s/%s",base,name);assert(n>0&&(size_t)n<cap);
}
int main(int argc,char **argv){
    assert(argc==3);
    different_ns("/proc/self/ns/mnt",argv[1]);different_ns("/proc/self/ns/pid",argv[2]);
    assert(getpid()==1);
    vr_resource_kernel_fd *proc=vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT);assert(proc);
    vr_resource_kernel_fd *process=vr_resource_kernel_proc_process(proc);assert(process);
    int flags=fcntl(vr_resource_kernel_borrow(proc),F_GETFD);assert(flags>=0&&(flags&FD_CLOEXEC));
    flags=fcntl(vr_resource_kernel_borrow(process),F_GETFD);assert(flags>=0&&(flags&FD_CLOEXEC));
    require_child(proc,"stat",VR_RESOURCE_KERNEL_REGULAR);
    require_child(proc,"meminfo",VR_RESOURCE_KERNEL_REGULAR);
    require_child(process,"status",VR_RESOURCE_KERNEL_REGULAR);
    require_child(process,"cgroup",VR_RESOURCE_KERNEL_REGULAR);
    reject_child(proc,"self",VR_RESOURCE_KERNEL_DIRECTORY);
    reject_child(process,"cwd",VR_RESOURCE_KERNEL_DIRECTORY);
    reject_child(proc,"stat",VR_RESOURCE_KERNEL_DIRECTORY);
    reject_child(proc,"1",VR_RESOURCE_KERNEL_REGULAR);
    reject_child(process,"missing-fixture",VR_RESOURCE_KERNEL_REGULAR);
    for(size_t i=0;i<5U;++i){
        const char *bad[]={"",".","..","../stat","/proc/stat"};
        reject_child(proc,bad[i],VR_RESOURCE_KERNEL_REGULAR);
    }
    char oversized[257];memset(oversized,'a',sizeof(oversized)-1U);oversized[sizeof(oversized)-1U]=0;
    reject_child(proc,oversized,VR_RESOURCE_KERNEL_REGULAR);
    assert(!vr_resource_kernel_proc_process(process));
    assert(!vr_resource_kernel_root_open((vr_resource_kernel_root)99));
    char root[]="/tmp/vr-resource-kernel-fd-XXXXXX";assert(mkdtemp(root));
    char file[256],fifo[256],cpu[256],cpuacct[256],memory[256];
    join(file,sizeof(file),root,"inert");join(fifo,sizeof(fifo),root,"pipe");
    join(cpu,sizeof(cpu),root,"cpu");join(cpuacct,sizeof(cpuacct),root,"cpu,cpuacct");join(memory,sizeof(memory),root,"memory");
    int fd=open(file,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);assert(fd>=0);assert(!close(fd));
    assert(!mkfifo(fifo,0600));assert(!mkdir(cpu,0700));assert(!symlink("cpu",cpuacct));assert(!mkfifo(memory,0600));

    /* Same kernel FS bind and foreign ordinary regular/FIFO bind must
     * all be rejected before a metric read, original child unaffected.
     */
    reject_mount_child(process,"/proc/1/stat","/proc/1/status");
    reject_mount_child(process,file,"/proc/1/status");
    reject_mount_child(process,fifo,"/proc/1/status");
    assert(!mount(root,"/proc/1",NULL,MS_BIND,NULL));
    assert(!vr_resource_kernel_proc_process(proc));
    reject_child(proc,"1",VR_RESOURCE_KERNEL_DIRECTORY);
    require_child(process,"status",VR_RESOURCE_KERNEL_REGULAR);
    assert(!umount2("/proc/1",MNT_DETACH));
    vr_resource_kernel_fd *reopened=vr_resource_kernel_proc_process(proc);assert(reopened);
    vr_resource_kernel_close(reopened);
    assert(!mount("/proc/1","/proc",NULL,MS_BIND,NULL));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT));
    require_child(proc,"stat",VR_RESOURCE_KERNEL_REGULAR);
    assert(!umount2("/proc",MNT_DETACH));
    assert(!mount(root,"/proc",NULL,MS_BIND,NULL));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT));
    require_child(proc,"stat",VR_RESOURCE_KERNEL_REGULAR);
    require_child(process,"status",VR_RESOURCE_KERNEL_REGULAR);
    vr_resource_kernel_fd *again=vr_resource_kernel_proc_process(proc);assert(again);
    vr_resource_kernel_close(again);
    assert(!umount2("/proc",MNT_DETACH));

    /* Never inspect the enclosing real cgroup mount. Cover it with an
     * inert private specimen; tmpfs/ordinary root, symlink/FIFO
     * controller roots cannot establish kernel identity.
     */
    assert(!mount(root,"/sys/fs/cgroup",NULL,MS_BIND,NULL));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_ROOT));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_CPU));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_CPUACCT));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_MEMORY));
    assert(!umount2("/sys/fs/cgroup",MNT_DETACH));
    assert(!mount("/proc","/sys/fs/cgroup",NULL,MS_BIND,NULL));
    assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_ROOT));
    assert(!umount2("/sys/fs/cgroup",MNT_DETACH));
    puts("PASS fresh private proc root/current PID directory, no-symlink/no-magiclink/same-mount child identity, pinned roots across overmount, same-FS and foreign regular/FIFO bind refusal, proc-subtree/fake-root rejection");
    /* Optional real *new* read-only cgroup2 mount in a separate cgroup
     * namespace; no controller or membership modification, no metric
     * content read. If kernel disallows it, keep positive unqualified.
     */
    char cgdir[256];join(cgdir,sizeof(cgdir),root,"cgroup2");assert(!mkdir(cgdir,0700));
    int cgroup_ns=unshare(CLONE_NEWCGROUP);
    int cgroup_mount=cgroup_ns?-1:mount("none",cgdir,"cgroup2",MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC,NULL);
    if(!cgroup_ns&&!cgroup_mount){
        assert(!mount(cgdir,"/sys/fs/cgroup",NULL,MS_BIND,NULL));
        vr_resource_kernel_fd *cg=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_ROOT);assert(cg);
        struct statvfs vfs;assert(!fstatvfs(vr_resource_kernel_borrow(cg),&vfs)&&(vfs.f_flag&ST_RDONLY));
        require_child(cg,"cgroup.controllers",VR_RESOURCE_KERNEL_REGULAR);
        const char *controller="/sys/fs/cgroup/cgroup.controllers";
        assert(!mount(controller,controller,NULL,MS_BIND,NULL));
        reject_child(cg,"cgroup.controllers",VR_RESOURCE_KERNEL_REGULAR);
        assert(!umount2(controller,MNT_DETACH));
        assert(!mount(file,controller,NULL,MS_BIND,NULL));
        reject_child(cg,"cgroup.controllers",VR_RESOURCE_KERNEL_REGULAR);
        assert(!umount2(controller,MNT_DETACH));
        require_child(cg,"cgroup.controllers",VR_RESOURCE_KERNEL_REGULAR);
        reject_child(cg,"../cgroup.controllers",VR_RESOURCE_KERNEL_REGULAR);
        assert(!vr_resource_kernel_proc_process(cg));
        assert(!vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_CPU));
        vr_resource_kernel_close(cg);
        assert(!umount2("/sys/fs/cgroup",MNT_DETACH));
        assert(!umount2(cgdir,MNT_DETACH));
        puts("PASS newly mounted read-only private cgroup2 root identity/guarded child, same-FS and foreign bind refusal; no metrics read");
    }else printf("SKIP private cgroup2 %s: %s; real cgroup root positive unqualified\n",
        cgroup_ns?"namespace":"mount",strerror(errno));
    assert(!rmdir(cgdir));
    vr_resource_kernel_close(process);vr_resource_kernel_close(proc);
    assert(!unlink(file));assert(!unlink(fifo));assert(!rmdir(cpu));
    assert(!unlink(cpuacct));assert(!unlink(memory));assert(!rmdir(root));
    different_ns("/proc/self/ns/mnt",argv[1]);return 0;
}
