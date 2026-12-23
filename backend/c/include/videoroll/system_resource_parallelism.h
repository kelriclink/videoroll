#ifndef VIDEOROLL_SYSTEM_RESOURCE_PARALLELISM_H
#define VIDEOROLL_SYSTEM_RESOURCE_PARALLELISM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant Linux estimate matching original Rust std common hierarchy.
 * No host path acquisition. Caller supplies previously trusted directory
 * FDs for proc/self, cgroup root and optionally approved v1 mountpoints.
 * Test-only synthetic fixtures use private namespaces and pinned affinity.
 */
typedef struct {const char *mount_path;int directory_fd;} vr_resource_parallelism_mount;
uint64_t vr_resource_parallelism_quota(int proc_self_fd,int cgroup_fd,
    const vr_resource_parallelism_mount *approved,size_t count);
uint64_t vr_resource_parallelism_combine(bool affinity_ok,uint64_t affinity_count,int64_t online,uint64_t quota);
uint64_t vr_resource_parallelism_estimate(int proc_self_fd,int cgroup_fd,
    const vr_resource_parallelism_mount *approved,size_t count);
#endif
