#ifndef VIDEOROLL_SYSTEM_RESOURCE_CACHE_H
#define VIDEOROLL_SYSTEM_RESOURCE_CACHE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
/* Dormant synthetic-only single-worker coordinator. Tokens are not real
 * resource snapshots. No DB, host I/O, GPU, HTTP or WebSocket integration.
 */
typedef struct vr_resource_cache vr_resource_cache;
typedef struct vr_resource_cache_job vr_resource_cache_job;
typedef struct {bool is_null;uint64_t token;} vr_resource_nvidia_token;
typedef struct {uint64_t token;vr_resource_nvidia_token nvidia;} vr_resource_snapshot_token;
typedef enum {
    VR_RESOURCE_PENDING=0,VR_RESOURCE_OK,VR_RESOURCE_FAILED,VR_RESOURCE_CANCELLED,
    VR_RESOURCE_TIMEOUT,VR_RESOURCE_BUSY,VR_RESOURCE_STOPPED
} vr_resource_cache_state;
typedef int64_t (*vr_resource_cache_clock)(void *arg);
typedef bool (*vr_resource_cache_nvidia_fixture)(void *arg,const atomic_bool *cancelled,vr_resource_nvidia_token *out);
typedef bool (*vr_resource_cache_snapshot_fixture)(void *arg,const char *device_key,const atomic_bool *cancelled,
    vr_resource_nvidia_token nvidia,uint64_t *out);
vr_resource_cache *vr_resource_cache_create(unsigned int capacity,vr_resource_cache_clock clock,
    vr_resource_cache_nvidia_fixture nvidia,vr_resource_cache_snapshot_fixture snapshot,void *arg);
/* Owned immutable bounded JSON mode uses the same FIFO/TTL coordinator,
 * without NVIDIA-token fixtures. Callback returns malloc-owned NUL
 * terminated complete JSON (<=64KiB), in the clock's absolute deadline
 * domain, and transfers it even on failure. It must not retain/mutate it.
 * No persistent cache publication from abandoned callbacks.
 */
typedef struct vr_resource_json_snapshot vr_resource_json_snapshot;
typedef bool (*vr_resource_cache_json_sampler)(void *arg,const char *device_key,
    int64_t deadline,const atomic_bool *cancelled,char **body);
vr_resource_cache *vr_resource_cache_create_json(unsigned int capacity,vr_resource_cache_clock clock,
    vr_resource_cache_json_sampler sampler,void *arg);
/* Opt-in synthetic owned NVIDIA subcache: probe returns an owned public
 * JSON fragment including the literal "null" for a completed unavailable
 * query. FALSE means internal failure, not native unavailable, and does
 * not replace cache. Full sampler borrows that immutable JSON only for
 * the callback and must copy any data into its owned complete result.
 * Both callbacks obey the same absolute deadline and ownership caps.
 * Completed NVIDIA values are keyed independently of Intel, TTL 10s.
 */
typedef bool (*vr_resource_cache_nvidia_json_sampler)(void *arg,int64_t deadline,
    const atomic_bool *cancelled,char **body);
typedef bool (*vr_resource_cache_full_json_sampler)(void *arg,const char *device_key,
    int64_t deadline,const atomic_bool *cancelled,const char *nvidia_json,char **body);
vr_resource_cache *vr_resource_cache_create_json_nvidia(unsigned int capacity,vr_resource_cache_clock clock,
    vr_resource_cache_nvidia_json_sampler nvidia,vr_resource_cache_full_json_sampler sampler,void *arg);
/* Every successful poll with non-NULL out returns one owned reference,
 * valid after freeing job/cache; release it exactly once. Wrong-mode
 * polling is rejected. Immutable string is borrowed from that reference. */
bool vr_resource_cache_is_json(const vr_resource_cache *);
vr_resource_cache_state vr_resource_cache_poll_json(vr_resource_cache_job *,int64_t now_ms,
    vr_resource_json_snapshot **out);
const char *vr_resource_json_snapshot_body(const vr_resource_json_snapshot *);
void vr_resource_json_snapshot_release(vr_resource_json_snapshot *);
/* Caller owns returned handle; NULL plus immediate status if rejected.
 * timeout_ms 1..10000, same monotonic clock domain used by poll.
 * NULL key distinct from any present UTF-8 key (opaque string <=4096).
 */
vr_resource_cache_job *vr_resource_cache_submit(vr_resource_cache *,const char *device_key,uint32_t timeout_ms,
    vr_resource_cache_state *immediate);
vr_resource_cache_state vr_resource_cache_poll(vr_resource_cache_job *,int64_t now_ms,vr_resource_snapshot_token *out);
void vr_resource_cache_cancel(vr_resource_cache_job *);
void vr_resource_cache_job_free(vr_resource_cache_job *);
/* Stop nonblocking; worker/fixture may still own memory and capacity.
 * Bounded real-time stop wait; destroy refuses unless actually drained.
 * Handles remain valid after destroy (no pointer back to manager).
 */
void vr_resource_cache_stop(vr_resource_cache *);
bool vr_resource_cache_wait_stopped(vr_resource_cache *,uint32_t timeout_ms);
bool vr_resource_cache_destroy(vr_resource_cache *);
#endif
