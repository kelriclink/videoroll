#include "videoroll/vr_workflow.h"
#include <assert.h>

int main(void) {
    vr_workflow_snapshot s = {.state=VR_WF_PENDING, .attempts=6, .max_attempts=8,
        .evidence=VR_WF_RENDER_OK, .parallel_youdub=true, .dubbing_failed=true};
    assert(vr_workflow_required_dependencies(&s, VR_WF_SKIP_PUBLISH) == VR_WF_RENDER_OK);
    assert(vr_workflow_can_advance(&s, VR_WF_SKIP_PUBLISH));
    assert(!vr_workflow_can_advance(&s, VR_WF_CLEANUP));
    s.parallel_youdub = false;
    assert(!vr_workflow_can_advance(&s, VR_WF_SKIP_PUBLISH));
    s.auto_publish = true;
    s.evidence |= VR_WF_ARTIFACT_VERIFIED | VR_WF_DUB_OK;
    assert(!vr_workflow_can_advance(&s, VR_WF_PUBLISH));
    s.dubbing_failed = false;
    assert(vr_workflow_can_advance(&s, VR_WF_PUBLISH));
    s.evidence |= VR_WF_PUBLISH_RECEIPT | VR_WF_NO_RETAINERS;
    assert(vr_workflow_can_advance(&s, VR_WF_CLEANUP));
    assert(vr_workflow_transition(&s, VR_WF_START));
    assert(vr_workflow_transition(&s, VR_WF_AWAIT_EXTERNAL));
    assert(!vr_workflow_transition(&s, VR_WF_RETRY));
    assert(vr_workflow_transition(&s, VR_WF_EXTERNAL_UNKNOWN));
    assert(!vr_workflow_is_terminal(s.state));
    assert(!vr_workflow_transition(&s, VR_WF_CONFIRM));
    assert(!vr_workflow_transition(&s, VR_WF_RETRY));
    s.external_resolved = true;
    assert(vr_workflow_transition(&s, VR_WF_RETRY));
    assert(vr_workflow_transition(&s, VR_WF_START));
    assert(s.attempts == 8 && !vr_workflow_transition(&s, VR_WF_RETRY));
    assert(vr_workflow_transition(&s, VR_WF_FAIL));
    assert(vr_workflow_is_terminal(s.state));
    assert(!vr_workflow_transition(&s, VR_WF_START));
    assert(vr_workflow_is_terminal(VR_WF_CANCELED));
    assert(vr_workflow_is_terminal(VR_WF_SUCCEEDED));
    return 0;
}
