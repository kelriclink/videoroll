#ifndef VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_H
#define VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_H
#include "videoroll/system_resource_local.h"
#include "videoroll/system_resource_kernel_fd.h"
#include <stdatomic.h>
/* Dormant native fixed-file collector. Caller provides trusted directory
 * FDs; the legacy entry is for private synthetic proc/cgroup mounts only.
 * Kernel opt-in entry below requires actual pinned provider roots.
 * Captures owned C strings for the existing pure local DTO; caller attaches
 * bounded df stdout and configured media path before projection.
 */
typedef enum {
    VR_LOCAL_COLLECT_OK=0,VR_LOCAL_COLLECT_FAILED,VR_LOCAL_COLLECT_CANCELLED,VR_LOCAL_COLLECT_TIMEOUT
} vr_resource_local_collect_result;
typedef struct {
    vr_resource_local_input input;
    char *owned[11];
} vr_resource_local_snapshot;
int64_t vr_resource_local_monotonic_ms(void);
/* Absolute CLOCK_MONOTONIC deadline, max 10s from call. Cancellation
 * checked between nonblocking fixed-file operations and CPU delay.
 * Missing/unreadable/oversize ordinary fields => NULL, not invented data.
 * On non-OK output is empty. Valid directory FDs not consumed; -1 denotes
 * a missing root. Caller must clear a previous snapshot before reuse.
 */
vr_resource_local_collect_result vr_resource_local_collect(int proc_fd,int cgroup_fd,uint64_t available_parallelism,
    int64_t deadline_ms,const atomic_bool *cancelled,vr_resource_local_snapshot *out);
/* Opt-in actual kernel path. Caller-owned verified proc root required;
 * optional cgroup2 root; no v1 controller lookup until qualified.
 * All fixed file opens go through the pinned kernel provider. Same
 * snapshot/cap/delay/cancellation/absolute deadline contract as above;
 * missing fields remain unavailable. No path or raw directory FD input.
 * OS parallelism is still supplied by caller, not sampled here.
 * This is not wired to any live HTTP/WS/worker.
 */
vr_resource_local_collect_result vr_resource_local_collect_kernel(const vr_resource_kernel_fd *proc,
    const vr_resource_kernel_fd *cgroup2,uint64_t available_parallelism,int64_t deadline_ms,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out);
/* Qualified fixed v1 fallback controllers, identical original v2 precedence. */
vr_resource_local_collect_result vr_resource_local_collect_kernel_v1(const vr_resource_kernel_fd *proc,
    const vr_resource_kernel_fd *cgroup2,const vr_resource_kernel_fd *cpu,const vr_resource_kernel_fd *memory,
    uint64_t available_parallelism,int64_t deadline_ms,const atomic_bool *cancelled,vr_resource_local_snapshot *out);
void vr_resource_local_snapshot_clear(vr_resource_local_snapshot *);
#endif
