#include "videoroll/sau_publish_lifecycle_draft.h"
#include <assert.h>
#include <stdlib.h>
int main(void){
    vr_error e={0};vr_sau_draft_work work={0};vr_sau_draft_claim_result result;
    char *body=NULL;
    assert(vr_sau_publish_admit_draft(NULL,false,NULL,NULL,NULL,0,NULL,&body,&e)==409);
    assert(!body);
    assert(!vr_sau_publish_claim_draft(NULL,false,NULL,3600U,NULL,&result,&work,&e));
    assert(result==VR_SAU_DRAFT_HOLD);
    assert(!vr_sau_publish_start_draft(&work,&e));
    assert(!vr_sau_publish_finish_draft(NULL,NULL,&work,VR_SAU_DRAFT_EXPIRED,NULL,&e));
    return 0;
}
