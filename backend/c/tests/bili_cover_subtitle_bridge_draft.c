#include "videoroll/bilibili_worker_wire_bridge.h"
#include "videoroll/bilibili_wire_draft.h"
#include "videoroll/bili_subtitle_continuation_draft.h"
#include <assert.h>
int main(void){
    vr_error e;vr_error_clear(&e);
    assert(!vr_bili_wire_cover_ready_draft());
    assert(!vr_bili_subtitle_enqueue_ready_draft("10000000-0000-4000-8000-000000000001"));
    assert(vr_bili_worker_wire_bridge_draft(NULL,NULL,NULL,NULL,NULL,NULL,&e)==VR_BILI_BRIDGE_HELD);
    vr_bili_worker_proof *p=NULL;
    assert(!vr_bili_worker_capture_draft(NULL,NULL,NULL,NULL,&p,&e)&&!p);
    assert(vr_bili_subtitle_enqueue_optional_draft(NULL,NULL,NULL,NULL,&e)==VR_BILI_SUBTITLE_HELD);
    return 0;
}
