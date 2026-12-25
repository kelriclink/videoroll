#include "videoroll/publish_all_prepare_draft.h"
#include "videoroll/publish_all_guard.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    vr_error e={0};char *canonical=NULL,fp[65],*response=NULL;bool has_bili=false;
    const char *raw="{\"platforms\":[\"douyin\",\"kuaishou\"]}";
    assert(vr_publish_all_decode_draft(raw,strlen(raw),&canonical,fp,&e)==200&&canonical&&strlen(fp)==64U);
    assert(vr_publish_all_targets_draft(canonical,true,&has_bili,&e)==200&&!has_bili);free(canonical);
    raw="{\"platforms\":[\"bilibili\",\"douyin\"]}";
    assert(vr_publish_all_decode_draft(raw,strlen(raw),&canonical,fp,&e)==200);
    assert(vr_publish_all_targets_draft(canonical,false,&has_bili,&e)==409&&has_bili);free(canonical);
    assert(vr_publish_all_prepare_draft(NULL,NULL,NULL,NULL,0,NULL,NULL,&response,&e)==501&&!response);
    return 0;
}
