#ifndef VIDEOROLL_SYSTEM_RESOURCE_KERNEL_FD_H
#define VIDEOROLL_SYSTEM_RESOURCE_KERNEL_FD_H
#include <stdbool.h>
/* Linux trusted-kernel FD provider; dormant, no live sampler/HTTP linking.
 * Root names are fixed by this enum, never configurable or user supplied.
 * Require actual mount root + kernel FS magic; for proc also inode1 and
 * current numeric PID identity. Whole genuine kernel mounts can be valid
 * bind roots; mount names alone cannot attest cgroup controller membership.
 * The cgroup candidates are not yet qualified for resource collection.
 * Each handle owns its pinned FD; children anchor to the parent's mount.
 * No fallback to unguarded openat when openat2/statx is unsupported.
 * Cgroup v1 tmpfs layout is intentionally not trusted as a kernel cgroup;
 * independently fixed controller mount roots are available instead.
 */
typedef struct vr_resource_kernel_fd vr_resource_kernel_fd;
typedef enum {
    VR_RESOURCE_PROC_ROOT,VR_RESOURCE_CGROUP_ROOT,
    VR_RESOURCE_CGROUP_V1_CPU,VR_RESOURCE_CGROUP_V1_CPUACCT,
    VR_RESOURCE_CGROUP_V1_MEMORY
} vr_resource_kernel_root;
typedef enum {VR_RESOURCE_KERNEL_DIRECTORY,VR_RESOURCE_KERNEL_REGULAR} vr_resource_kernel_type;

vr_resource_kernel_fd *vr_resource_kernel_root_open(vr_resource_kernel_root);
/* Actual acquired root role, revalidated on pinned FD (not a child handle
 * or arbitrary fd of the same filesystem). cgroup2 only until the v1
 * controller mapping is qualified. */
bool vr_resource_kernel_is_proc_root(const vr_resource_kernel_fd *);
bool vr_resource_kernel_is_cgroup2_root(const vr_resource_kernel_fd *);
/* Verify the pinned v1 mount's exact ID, fixed mount path and controller
 * superoption from this process's trusted proc mountinfo. */
bool vr_resource_kernel_is_cgroup1_root(const vr_resource_kernel_fd *,const vr_resource_kernel_fd *,vr_resource_kernel_root);
/* Numeric current process directory on the verified proc root mount.
 * /proc/self is readlink-checked only, never followed to acquire a FD.
 */
vr_resource_kernel_fd *vr_resource_kernel_proc_process(const vr_resource_kernel_fd *proc);
/* One validated name component, no path/magic links or mount crossings;
 * require expected regular file or directory and same kernel FS/mount ID.
 * Caller must restrict names to its reviewed collector contract.
 */
vr_resource_kernel_fd *vr_resource_kernel_child(const vr_resource_kernel_fd *directory,
    const char *component,vr_resource_kernel_type);
/* Borrowed descriptor: no ownership transfer/dup or raw FD admission.
 * Do not close it or retain it past handle lifetime. Directory borrows
 * are for identity/introspection only; all child opens must use this API,
 * never feed them to the older unguarded synthetic collectors.
 */
int vr_resource_kernel_borrow(const vr_resource_kernel_fd *);
void vr_resource_kernel_close(vr_resource_kernel_fd *);
#endif
