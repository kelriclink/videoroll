#include "videoroll/publish_media_evidence_draft.h"
#include <assert.h>
int main(void){
    vr_error e;vr_error_clear(&e);vr_publish_media_scope *s=NULL;
    assert(vr_publish_media_scope_open_draft(NULL,NULL,NULL,NULL,NULL,NULL,&s,&e)==501);
    assert(s==NULL);
    assert(vr_publish_media_asset_draft(NULL,VR_MEDIA_FINAL,NULL,NULL,&e)==501);
    assert(vr_publish_media_probe_adapter_draft(NULL,NULL,NULL,NULL,NULL,false,NULL,&e)==501);
    assert(vr_publish_media_recheck_tx_draft(NULL,NULL,NULL,&e)==501);
    assert(vr_publish_media_scope_close_draft(&s,&e)==200&&s==NULL);
    return 0;
}
