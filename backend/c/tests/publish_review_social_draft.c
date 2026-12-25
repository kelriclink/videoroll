#include "videoroll/publish_review_social_draft.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    vr_error e={0};char *snapshot=NULL;
    const char *raw="{\"title\":\"synthetic\",\"desc\":\"example\",\"custom\":{\"social_only\":true}}";
    assert(vr_publish_review_social_snapshot_draft(raw,&snapshot,&e)==200);
    assert(snapshot&&strstr(snapshot,"social_only")&&!strstr(snapshot,"copyright"));free(snapshot);
    assert(vr_publish_review_social_snapshot_draft("{\"title\":\"synthetic\",\"uncertain\":1.25}",&snapshot,&e)==501&&!snapshot);
    vr_model_result result={0};
    assert(!vr_review_fixture_transport(NULL,NULL,NULL,0,0,0,NULL,&result,&e)&&!result.envelope);
    assert(vr_publish_review_ensure_social_approved(NULL,NULL,NULL,NULL,NULL,NULL,&e)==501);
    return 0;
}
