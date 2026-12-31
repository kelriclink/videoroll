#ifndef VR_WORKFLOW_H
#define VR_WORKFLOW_H
#include <stdbool.h>

/* Pure policy for one operation in one workflow generation. Callers must
 * establish ownership, generation, leases and durable evidence separately. */
typedef enum {
    VR_WF_PENDING, VR_WF_RUNNING, VR_WF_AWAITING, VR_WF_UNKNOWN,
    VR_WF_SUCCEEDED, VR_WF_FAILED, VR_WF_CANCELED
} vr_workflow_state;
typedef enum {
    VR_WF_START, VR_WF_AWAIT_EXTERNAL, VR_WF_EXTERNAL_UNKNOWN, VR_WF_CONFIRM,
    VR_WF_RETRY, VR_WF_FAIL, VR_WF_CANCEL
} vr_workflow_event;
typedef enum { VR_WF_PUBLISH, VR_WF_SKIP_PUBLISH, VR_WF_CLEANUP } vr_workflow_action;
enum {
    VR_WF_RENDER_OK = 1U, VR_WF_DUB_OK = 2U, VR_WF_PUBLISH_RECEIPT = 4U,
    VR_WF_ARTIFACT_VERIFIED = 8U, VR_WF_NO_RETAINERS = 16U
};
typedef struct {
    vr_workflow_state state;
    unsigned attempts, max_attempts, evidence;
    bool auto_publish, parallel_youdub, dubbing_failed;
    bool external_resolved; /* verified receipt or definitive failure, never a timeout */
} vr_workflow_snapshot;

bool vr_workflow_is_terminal(vr_workflow_state state);
unsigned vr_workflow_required_dependencies(const vr_workflow_snapshot *, vr_workflow_action);
bool vr_workflow_can_advance(const vr_workflow_snapshot *, vr_workflow_action);
/* Returns false without modifying snapshot for a forbidden transition. */
bool vr_workflow_transition(vr_workflow_snapshot *, vr_workflow_event);
#endif
