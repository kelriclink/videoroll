#include "videoroll/dynamic_publish_profile_draft.h"
#include <assert.h>
#include <string.h>
int main(void){
    vr_error e;vr_auto_publish_selection s;vr_error_clear(&e);
    assert(vr_auto_publish_select_draft("{}","{}",&s,&e)==200&&s.enabled&&s.count==0);
    assert(vr_auto_publish_branch_draft(&s,true,true)==VR_AUTO_SKIP);
    assert(vr_auto_publish_select_draft("{\"auto_publish\":false,\"auto_publish_platforms\":[\"bilibili\"]}","{\"auto_publish\":null,\"auto_publish_platforms\":[\"douyin\",\"bilibili\",\"douyin\"]}",&s,&e)==200);
    assert(!s.enabled&&s.count==2&&!strcmp(s.targets[0],"douyin")&&!strcmp(s.targets[1],"bilibili"));
    assert(vr_auto_publish_select_draft("{}","{\"auto_publish_platforms\":null}",&s,&e)==400);
    assert(vr_auto_publish_select_draft("{}","{\"auto_publish_platforms\":[\"bilibili\",\"bilibili\",\"bilibili\",\"bilibili\",\"bilibili\"]}",&s,&e)==400);
    assert(vr_auto_publish_select_draft("{}","{\"auto_publish_platforms\":[\"douyin\"]}",&s,&e)==200);
    assert(vr_auto_publish_branch_draft(&s,true,true)==VR_AUTO_MIXED);
    assert(vr_auto_publish_branch_draft(&s,false,true)==VR_AUTO_DIRECT_BILI);
    assert(vr_auto_publish_branch_draft(&s,false,false)==VR_AUTO_REMOTE);
    vr_auto_profile_prepared p={0};
    assert(vr_auto_profile_prepare_draft(NULL,NULL,true,true,NULL,NULL,NULL,NULL,&p,&e)==501);
    assert(!p.body&&!p.snapshot&&!p.p2_key);vr_auto_profile_prepared_clear(&p);
    return 0;
}
