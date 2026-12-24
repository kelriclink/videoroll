#ifndef VIDEOROLL_SYSTEM_RESOURCE_ENVELOPE_H
#define VIDEOROLL_SYSTEM_RESOURCE_ENVELOPE_H
#include "videoroll/system_resource_local.h"
#include "videoroll/system_resource_gpu_projection.h"
/* Synthetic test-only complete DTO composition. All paths/metadata/bytes
 * and clocks supplied by isolated fixture, no actual probe/DB/route.
 */
typedef struct {
    const vr_resource_local_input *local;
    const char *sampled_at,*nvidia_at,*device_key;
    bool intel_exists;
    const char *intel_vendor,*intel_pci,*intel_slot,*intel_driver;
    /* Already projected public engine array/null from the bounded PMU
     * child adapter; NULL indicates unavailable. Never transport raw stdout. */
    const char *pmu_json;
    const unsigned char *gpu,*procs,*readiness;
    size_t gpu_len,procs_len,readiness_len;
    const vr_resource_role_specimen *roles;
    size_t role_count;
    int64_t now;
} vr_resource_envelope_input;
bool vr_resource_envelope_project(const vr_resource_envelope_input *,char **body);
/* Exact original resource event shape with injected synthetic event ID. */
bool vr_resource_envelope_event(const char *sample,const char *event_id,char **body);
#endif
