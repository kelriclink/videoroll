#ifndef VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_CORE_H
#define VIDEOROLL_SYSTEM_RESOURCE_LOCAL_COLLECT_CORE_H
#include "videoroll/system_resource_local_collect.h"
/* Internal shared bounded acquisition sequence. Only the legacy synthetic
 * and pinned kernel adapters supply these open/close callbacks. Callers
 * cannot choose names/caps/field order, and no callback is public API.
 */
typedef enum {
    VR_LOCAL_CPU_STAT,VR_LOCAL_MEMINFO,VR_LOCAL_LOADAVG,
    VR_LOCAL_MEM_V2_MAX,VR_LOCAL_MEM_V2_CURRENT,
    VR_LOCAL_MEM_V1_MAX,VR_LOCAL_MEM_V1_CURRENT,
    VR_LOCAL_CPU_V2_MAX,VR_LOCAL_CPU_V1_QUOTA,VR_LOCAL_CPU_V1_PERIOD
} vr_local_field;
typedef struct {int fd;void *owner;} vr_local_open_field;
typedef vr_local_open_field (*vr_local_open)(void *,vr_local_field);
typedef void (*vr_local_close)(void *,vr_local_open_field);
vr_resource_local_collect_result vr_resource_local_collect_core(vr_local_open open_field,
    vr_local_close close_field,void *context,bool v1,uint64_t cores,int64_t deadline,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out);
#endif
