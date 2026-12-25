#include "videoroll/bilibili_direct_enqueue.h"
#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/publish_prepared_admission.h"
#include "videoroll/publish_media_locked_bridge_draft.h"
#include <assert.h>
#include <string.h>
int main(void){
    vr_error e={0};char task[37]={0},account[37]={0};bool has=false,plain=false,uncertain=false;
    const char raw[]="{\"task_id\":\"10000000-0000-4000-8000-000000000001\",\"video\":{\"key\":\"v2/render/example\"},\"meta\":{}}";
    assert(vr_bili_direct_scope_identity_draft(raw,strlen(raw),task,account,&has,&plain,&e)==200);
    assert(!strcmp(task,"10000000-0000-4000-8000-000000000001")&&!has&&!account[0]);
    assert(vr_bili_direct_scope_identity_draft(raw,strlen(raw),task,account,&has,&plain,&e)==501);
    vr_publish_media_scope *scope=NULL;char *response=NULL;
    assert(vr_publish_media_direct_scope_open_draft(NULL,NULL,NULL,NULL,NULL,&scope,&e)==501&&!scope);
    assert(vr_bili_direct_enqueue_locked_draft(NULL,NULL,NULL,raw,strlen(raw),NULL,NULL,NULL,&response,&plain,&uncertain,&e)==501&&!response&&!uncertain);
    char retained[]="owned";response=retained;
    assert(vr_bili_direct_enqueue_locked_draft(NULL,NULL,NULL,raw,strlen(raw),NULL,NULL,NULL,&response,&plain,&uncertain,&e)==501&&response==retained);
    assert(vr_bili_publish_prepared_tx_locked_draft(NULL,NULL,NULL,NULL,NULL,NULL,&response,&e)==501&&response==retained);
    assert(vr_publish_manual_locked_admit_draft(NULL,NULL,NULL,NULL,0,NULL,NULL,NULL,&response,&e)==501&&response==retained);
    return 0;
}
