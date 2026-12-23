#ifndef VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_H
#define VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_H
#include "videoroll/system_resource_local.h"
#include <stdatomic.h>
/* Dormant native fixed-file collector. Caller provides trusted directory
 * FDs; tests only provide private synthetic proc/cgroup mounts. No path
 * opening on host or GPU/commands; future live FD trust separate review.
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
void vr_resource_local_snapshot_clear(vr_resource_local_snapshot *);
#endif
