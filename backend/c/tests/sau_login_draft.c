#include "videoroll/sau_login_draft.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    static const char valid[]="{\"account_name\":\"fixture\"}";
    static const char extra[]="{\"account_name\":\"fixture\",\"extra\":null}";
    static const char duplicate[]="{\"account_name\":\"one\",\"account_name\":\"two\"}";
    char name[65];size_t length=0;
    assert(vr_sau_login_parse_draft(valid,strlen(valid),name,sizeof(name),&length)&&length==7U&&!strcmp(name,"fixture"));
    assert(!vr_sau_login_parse_draft(extra,strlen(extra),name,sizeof(name),&length));
    assert(!vr_sau_login_parse_draft(duplicate,strlen(duplicate),name,sizeof(name),&length));
    char *body=NULL;
    assert(vr_sau_proxy_login_draft(NULL,false,NULL,NULL,0,NULL,&body)==409U);free(body);
    return 0;
}
