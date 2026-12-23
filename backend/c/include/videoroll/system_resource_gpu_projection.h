#ifndef VIDEOROLL_SYSTEM_RESOURCE_GPU_PROJECTION_H
#define VIDEOROLL_SYSTEM_RESOURCE_GPU_PROJECTION_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Dormant synthetic-only projections. No process/device/HTTP I/O.
 * Raw stdout byte length is explicit; NULL means unavailable.
 * NVIDIA caller supplies synthetic PID role specimens, never host reads.
 * Result is only public DTO fragment (NVIDIA devices/processes, Intel array
 * or null); no sampled_at, raw cmdline, or per-client internals.
 */
typedef struct {uint32_t pid;const unsigned char *specimen;size_t length;} vr_resource_role_specimen;
bool vr_resource_nvidia_project(const unsigned char *gpu,size_t gpu_len,const unsigned char *procs,size_t procs_len,
    const vr_resource_role_specimen *roles,size_t role_count,char **body);
bool vr_resource_pmu_project(const unsigned char *stream,size_t length,char **body);
#endif
