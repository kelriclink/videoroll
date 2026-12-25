#include "videoroll/bilibili_type_recommend_draft.h"
#include <assert.h>
#include <string.h>
#include <stdlib.h>
int main(void){
    vr_error e={0};vr_bili_recommend_input input={0};
    const char *v="{\"task_id\":null,\"text\":\"synthetic\",\"ignored\":true}";
    assert(vr_bili_recommend_parse_draft(v,strlen(v),&input,&e)&&!input.task[0]&&input.text_length==9U&&!strcmp(input.text,"synthetic"));
    vr_bili_recommend_clear_draft(&input);
    v="{\"text\":null,\"text\":\"other\"}";
    assert(!vr_bili_recommend_parse_draft(v,strlen(v),&input,&e));
    char *out=NULL;
    assert(vr_bili_recommend_draft(NULL,false,NULL,0,0,NULL,0,NULL,&out,&e)==409&&!out);
    free(out);return 0;
}
