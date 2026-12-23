#ifndef VIDEOROLL_SYSTEM_RESOURCE_LOCAL_H
#define VIDEOROLL_SYSTEM_RESOURCE_LOCAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant pure CPU/memory/cgroup/disk DTO projection. Inputs are bounded
 * snapshots supplied by caller; NULL means unavailable. No host I/O/commands.
 * Parallelism is already the OS/runtime available_parallelism result.
 */
typedef struct {
    const char *cpu_start,*cpu_end,*meminfo,*loadavg;
    const char *mem_v2_max,*mem_v2_current,*mem_v1_max,*mem_v1_current;
    const char *cpu_v2_max,*cpu_v1_quota,*cpu_v1_period;
    const char *df_root,*df_media,*media_path;
    uint64_t parallelism;
} vr_resource_local_input;
/* Original first CPU snapshot validity (no sample delay on failure). */
bool vr_resource_local_cpu_valid(const char *raw);
bool vr_resource_local_cgroup_v2_valid(const char *max,const char *current);
bool vr_resource_local_cpu_v2_quota_valid(const char *raw);
bool vr_resource_local_json(const vr_resource_local_input *input,char **body);
#endif
