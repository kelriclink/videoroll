#ifndef VR_AGENT_JOB_DEFINED
#define VR_AGENT_JOB_DEFINED
#include <stdint.h>
typedef struct vr_agent_job {
    const char *id, *lease_token, *workflow_id, *task_id, *stage;
    int64_t generation;
} vr_agent_job;
#endif
