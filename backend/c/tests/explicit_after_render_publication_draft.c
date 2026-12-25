#include "videoroll/explicit_after_render_publication_draft.h"
#include "videoroll/publish_all_guard.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    vr_error e={0};vr_after_render_receipt receipt={0};
    assert(vr_explicit_after_render_publish_draft(NULL,NULL,NULL,NULL,NULL,&receipt,&e)==501);
    assert(!receipt.already_awaiting&&!receipt.ticket[0]);
    const char *raw="{\"platforms\":[\"bilibili\"]}";
    char *canonical=NULL,fp[65];bool has_bili=false;
    assert(vr_publish_all_decode_draft(raw,strlen(raw),&canonical,fp,&e)==200);
    assert(vr_publish_all_targets_draft(canonical,true,&has_bili,&e)==400&&has_bili);
    assert(vr_publish_all_targets_auto_draft(canonical,true,&e)==200);
    free(canonical);return 0;
}
