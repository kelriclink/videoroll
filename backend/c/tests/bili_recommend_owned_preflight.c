#include "videoroll/bilibili_recommend_trusted.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/secret_compat.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(const char *body,int expected,bool expected_plain){
    vr_error e={0};bool plain=false;
    assert(vr_bili_recommend_request_preflight(body,strlen(body),&plain,&e)==expected);
    assert(plain==expected_plain);
}
int main(void){
    check("{}",200,false);
    check("{\"task_id\":null,\"text\":null}",200,false);
    check("{\"task_id\":\"764B1031-BA54-4AFE-B2D7-15929D484C4A\",\"text\":\"测试\",\"ignored\":17}",200,false);
    check("{\"task_id\":\"764b1031ba544afeb2d715929d484c4a\"}",200,false);
    check("[null,null]",200,false);
    check("[null,\"text\"]",200,false);
    check("[\"764B1031-BA54-4AFE-B2D7-15929D484C4A\",null]",200,false);
    check("[\"764b1031ba544afeb2d715929d484c4a\",\"测试\"]",200,false);
    check("[]",422,true);
    check("[null]",422,true);
    check("[null,null,null]",422,true);
    check("[1,null]",422,true);
    check("[null,1]",422,true);
    check("[\"text\",null]",422,true);
    check("[null,\"a\\u0000b\"]",501,false);
    check("{",400,true);
    check("{\"text\":1}",422,true);
    check("{\"task_id\":\"invalid\"}",422,true);
    check("{\"text\":\"a\",\"text\":\"b\"}",422,true);
    check("{\"text\":\"a\\u0000b\"}",501,false);
    vr_error e={0};char *response=NULL;bool plain=false;
    atomic_bool cancel=false,stop=false;
    /* Normal build must remain hard-held, even with canonical body. */
    assert(vr_bili_recommend_trusted(NULL,"{}",2U,&cancel,&stop,&response,&plain,&e)==501);
    assert(!response&&!plain);
    assert(vr_bili_recommend_owned_deadline(NULL,"{}",2U,&cancel,&stop,INT64_MAX,&response,&plain,&e)==501);
    assert(!response&&!plain);
    const char seq[]="[null,\"text\"]";
    assert(vr_bili_recommend_owned_deadline(NULL,seq,strlen(seq),&cancel,&stop,INT64_MAX,&response,&plain,&e)==501);
    assert(!response&&!plain);
    const char cookie[]="{\"cookie_enc\":null,\"sessdata_enc\":\"dbplain:v1:test-session\",\"bili_jct_enc\":\"dbplain:v1:test-xsrf\"}";
    char *header=NULL;size_t n=0U;
    assert(vr_bilibili_cookie_decode_owned_projection(cookie,strlen(cookie),&header,&n,&e));
    assert(n==strlen("SESSDATA=test-session; bili_jct=test-xsrf")&&!strcmp(header,"SESSDATA=test-session; bili_jct=test-xsrf"));
    vr_secret_compat_free(header,n);header=NULL;n=0U;
    const char opaque[]="{\"cookie_enc\":\"gAAAA-unqualified-key-file-format\"}";
    assert(!vr_bilibili_cookie_decode_owned_projection(opaque,strlen(opaque),&header,&n,&e));
    assert(!header&&!n);
    puts("PASS typed recommendation preflight/default transport held/projected synthetic cookie");
    return 0;
}
