#ifndef VIDEOROLL_SYSTEM_RESOURCE_GPU_PROJECTION_H
#define VIDEOROLL_SYSTEM_RESOURCE_GPU_PROJECTION_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "videoroll/system_resource_probe.h"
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
/* Streaming prefix state: caller retains the same growing raw prefix for
 * each read. DONE owns the public JSON fragment, including literal "null";
 * MORE is an unfinished prefix, INVALID/ERROR are terminal with no output. */
typedef struct {size_t offset,previous_len;unsigned int seen;} vr_resource_pmu_prefix;
typedef enum {VR_PMU_MORE,VR_PMU_DONE,VR_PMU_INVALID,VR_PMU_ERROR} vr_resource_pmu_result;
vr_resource_pmu_result vr_resource_pmu_feed(vr_resource_pmu_prefix *state,
    const unsigned char *stream,size_t length,char **body);
/* Fixture-only actual bounded process/stream adapter. No host GPU command. */
vr_resource_probe_result vr_resource_pmu_test_sample(const char *fixture_bin,
    const char *mount_namespace,const char *device,const atomic_bool *cancelled,char **body);
vr_resource_probe_result vr_resource_pmu_live_sample(const char *device,const atomic_bool *cancelled,char **body);
#endif
