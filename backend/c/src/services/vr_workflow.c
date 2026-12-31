#include "videoroll/vr_workflow.h"
#include <limits.h>

bool vr_workflow_is_terminal(vr_workflow_state state) {
    return state == VR_WF_SUCCEEDED || state == VR_WF_FAILED || state == VR_WF_CANCELED;
}
unsigned vr_workflow_required_dependencies(const vr_workflow_snapshot *s, vr_workflow_action action) {
    if (!s) return UINT_MAX;
    switch (action) {
    case VR_WF_PUBLISH:
        return VR_WF_RENDER_OK | VR_WF_DUB_OK | VR_WF_ARTIFACT_VERIFIED;
    case VR_WF_SKIP_PUBLISH:
        /* Preserve the failed side branch. This exception never authorizes
         * publishing or deleting anything, only the no-target skip. */
        if (!s->auto_publish && s->parallel_youdub && s->dubbing_failed) return VR_WF_RENDER_OK;
        return VR_WF_RENDER_OK | VR_WF_DUB_OK;
    case VR_WF_CLEANUP:
        return VR_WF_PUBLISH_RECEIPT | VR_WF_NO_RETAINERS | VR_WF_ARTIFACT_VERIFIED;
    }
    return UINT_MAX;
}
bool vr_workflow_can_advance(const vr_workflow_snapshot *s, vr_workflow_action action) {
    if (!s || s->state != VR_WF_PENDING || s->attempts >= s->max_attempts) return false;
    if ((action == VR_WF_PUBLISH && !s->auto_publish) ||
        (action == VR_WF_SKIP_PUBLISH && s->auto_publish)) return false;
    unsigned required = vr_workflow_required_dependencies(s, action);
    if ((required & VR_WF_DUB_OK) && s->dubbing_failed) return false;
    return required != UINT_MAX && (required & s->evidence) == required;
}
bool vr_workflow_transition(vr_workflow_snapshot *s, vr_workflow_event event) {
    if (!s || (unsigned)s->state > VR_WF_CANCELED || vr_workflow_is_terminal(s->state)) return false;
    if ((s->state == VR_WF_UNKNOWN || s->state == VR_WF_AWAITING) &&
        !s->external_resolved && event != VR_WF_EXTERNAL_UNKNOWN) return false;
    switch (event) {
    case VR_WF_START:
        if (s->state != VR_WF_PENDING || s->attempts >= s->max_attempts) return false;
        ++s->attempts;
        s->state = VR_WF_RUNNING;
        break;
    case VR_WF_AWAIT_EXTERNAL:
        if (s->state != VR_WF_RUNNING) return false;
        s->state = VR_WF_AWAITING;
        break;
    case VR_WF_EXTERNAL_UNKNOWN:
        if (s->state != VR_WF_RUNNING && s->state != VR_WF_AWAITING) return false;
        s->state = VR_WF_UNKNOWN;
        break;
    case VR_WF_CONFIRM:
        if (s->state == VR_WF_PENDING) return false;
        s->state = VR_WF_SUCCEEDED;
        break;
    case VR_WF_RETRY:
        if (s->state == VR_WF_PENDING || s->attempts >= s->max_attempts) return false;
        s->state = VR_WF_PENDING;
        break;
    case VR_WF_FAIL: s->state = VR_WF_FAILED; break;
    case VR_WF_CANCEL: s->state = VR_WF_CANCELED; break;
    default: return false;
    }
    s->external_resolved = false;
    return true;
}
