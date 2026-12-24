#ifndef VIDEOROLL_SYSTEM_RESOURCE_LOCAL_SAMPLER_H
#define VIDEOROLL_SYSTEM_RESOURCE_LOCAL_SAMPLER_H
#include "videoroll/system_resource_cache.h"
#include "videoroll/system_resource_local_collect.h"
/* Opt-in owned local DTO fragment, not full ResourceSample/HTTP.
 * Caller retains context and trusted roots until worker has drained.
 * No GPU/disk probes; parallelism supplied by caller. */
typedef struct {
    const vr_resource_kernel_fd *proc,*cgroup2;
    uint64_t parallelism;
} vr_resource_local_sampler;
vr_resource_cache *vr_resource_local_sampler_create(unsigned capacity,vr_resource_local_sampler *);
/* Caller runs effective-profile loader off the event loop on EVERY
 * request before cache admission; on missing row supply "{}".
 * Callback transfers allocated NUL-terminated profile (even on error). This interface
 * abstracts settings::effective; no production DB access wired. */
typedef bool (*vr_resource_profile_read)(void *arg,char **profile);
vr_resource_cache_job *vr_resource_local_sampler_submit(vr_resource_cache *,vr_resource_profile_read,
    void *arg,const unsigned char *device_env,size_t env_length,uint32_t timeout,
    vr_resource_cache_state *immediate);
#endif
