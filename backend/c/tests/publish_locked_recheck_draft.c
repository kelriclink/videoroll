#include "videoroll/publish_media_locked_bridge_draft.h"
#include "videoroll/explicit_after_render_publication_draft.h"
#include "videoroll/dynamic_publish_profile_draft.h"
#include <assert.h>
#include <string.h>
int main(void){
    vr_error e;vr_error_clear(&e);char *result=NULL;
    vr_publish_all_proof_adapters ops={0};
    assert(vr_publish_media_bind_locked_draft(&ops,NULL,&e)==501&&!ops.media_context);
    assert(vr_publish_all_prepare_locked_draft(NULL,NULL,NULL,NULL,0,&ops,NULL,&result,&e)==501&&!result);
    assert(vr_mixed_publish_prepared_locked_draft(NULL,NULL,NULL,NULL,NULL,NULL,&result,&e)==501&&!result);
    char retained[]="owned";result=retained;
    assert(vr_mixed_publish_prepared_locked_draft(NULL,NULL,NULL,NULL,NULL,NULL,&result,&e)==501&&result==retained);
    assert(vr_publish_all_prepare_locked_draft(NULL,NULL,NULL,NULL,0,&ops,NULL,&result,&e)==501&&result==retained);
    vr_after_render_receipt receipt={0};receipt.commit_uncertain=true;
    assert(vr_explicit_after_render_publish_draft(NULL,NULL,NULL,&ops,NULL,&receipt,&e)==501&&receipt.commit_uncertain);
    vr_auto_profile_prepared prepared={0};prepared.body=retained;
    assert(vr_auto_profile_prepare_draft(NULL,NULL,true,true,NULL,NULL,NULL,NULL,&prepared,&e)==501&&prepared.body==retained);
    return 0;
}
