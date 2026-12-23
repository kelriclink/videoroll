/* Pure egress validation. Never create a socket or resolve a hostname.
 * Vectors include original Rust public_ip/target/request_headers tests
 * plus conservative C pre-transport safety differences. */
#include "videoroll/egress_policy.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do {if(!(c)){fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#c);exit(1);}}while(0)
static struct sockaddr_storage address(const char *text,uint16_t port){
    struct sockaddr_storage out={0};
    struct sockaddr_in v4={.sin_family=AF_INET,.sin_port=htons(port)};
    if(inet_pton(AF_INET,text,&v4.sin_addr)==1){memcpy(&out,&v4,sizeof(v4));return out;}
    struct sockaddr_in6 v6={.sin6_family=AF_INET6,.sin6_port=htons(port)};
    CHECK(inet_pton(AF_INET6,text,&v6.sin6_addr)==1);memcpy(&out,&v6,sizeof(v6));return out;
}
static void expect_ip(const char *text,bool expected){
    struct sockaddr_storage a=address(text,443U);
    if(vr_egress_public_address(&a)!=expected){fprintf(stderr,"IP policy mismatch: %s\n",text);exit(1);}
}
static void expect_target(const char *url,bool expected){
    vr_egress_target t;vr_egress_rejection e;
    bool actual=vr_egress_target_candidate(url,strlen(url),&t,&e);
    if(actual!=expected){fprintf(stderr,"URL policy mismatch: %s expected %d got %d (%s)\n",url,expected,actual,e.detail?e.detail:"none");exit(1);}
    if(!actual)CHECK(e.status==403U&&t.canonical_url[0]==0);
    else CHECK(e.status==0&&t.host[0]&&t.port>0);
}
static void expect_request(const char *json,unsigned int status){
    vr_egress_request r;vr_egress_rejection e;
    bool ok=vr_egress_request_candidate(json,strlen(json),&r,&e);
    if(ok!=(status==0)||e.status!=status){fprintf(stderr,"request policy mismatch expected %u got %u: %s\n",status,e.status,json);exit(1);}
    if(!ok)CHECK(r.target.host[0]==0);
}
int main(void){
    const char *denied[]={
      "0.0.0.0","0.255.255.255","10.2.3.4","100.64.0.1","100.127.255.255",
      "127.0.0.1","127.255.255.255","169.254.169.254","172.16.0.0","172.31.2.5",
      "192.0.0.1","192.0.2.2","192.88.99.4","192.168.1.1","198.18.0.1","198.19.255.255",
      "198.51.100.1","203.0.113.2","224.0.0.5","239.255.255.255","240.0.0.1","255.255.255.255",
      "::","::1","fe80::1","fd00::1","ff02::1","2001:db8::1","::ffff:127.0.0.1",
      "::ffff:169.254.169.254","::ffff:192.168.1.1","64:ff9b::7f00:1","64:ff9b:1::1",
      "2002:7f00:0001::","2001::1","2001:2::1","2001:10::1","2001:20::1",
      "2001:1ff::1","3fff::1","3fff:fff::1","4000::1"};
    for(size_t i=0;i<sizeof(denied)/sizeof(denied[0]);i++)expect_ip(denied[i],false);
    const char *public_examples[]={"8.8.8.8","1.1.1.1","100.63.255.255","100.128.0.0","172.15.255.255","172.32.0.0",
      "198.17.255.255","198.20.0.0","2606:4700:4700::1111","2001:4860:4860::8888","::ffff:8.8.8.8","2001:200::1"};
    for(size_t i=0;i<sizeof(public_examples)/sizeof(public_examples[0]);i++)expect_ip(public_examples[i],true);
    struct sockaddr_storage scoped=address("2606:4700::1111",443);
    struct sockaddr_in6 scope;memcpy(&scope,&scoped,sizeof(scope));scope.sin6_scope_id=1;memcpy(&scoped,&scope,sizeof(scope));CHECK(!vr_egress_public_address(&scoped));
    struct sockaddr_storage unknown={.ss_family=AF_UNIX};CHECK(!vr_egress_public_address(&unknown));CHECK(!vr_egress_public_address(NULL));
    const char *bad_targets[]={
      "","file:///etc/passwd","gopher://example.com/","ftp://example.com/","data:text/plain,x","//example.com/",
      "http://127.0.0.1:12345","http://127.0.0.1/","http://169.254.169.254/latest/meta-data/",
      "http://10.0.0.1/","http://192.168.1.1/","https://alice:secret@example.com/",
      "https://@example.com/","https://example.com:444/a","http://example.com/#frag","http://example.com/#",
      "http://127.1/","http://2130706433/","http://0x7f000001/","http://0177.0.0.1/",
      "http://0x7f.0.0.1/","http://127.0.0.01/","https://127.0.0.2:18098/","http://[::1]/",
      "http://[::ffff:127.0.0.1]/","http://[fe80::1%25eth0]/","http://[2001:db8::1]/",
      "http://%31%32%37.0.0.1/","http://example.com\\@127.0.0.1/","http://example.com\\secret",
      "http://example.com:080/","http://example.com:/","http:example.com/","http://localhost/",
      "http://foo/","http://-a.example/","http://a..example/","http://a.example-/","http://example.com /",
      " http://example.com/","https://例子.example/","http://example.com/\n","http://example.com\t/"};
    for(size_t i=0;i<sizeof(bad_targets)/sizeof(bad_targets[0]);i++)expect_target(bad_targets[i],false);
    const char *candidates[]={"https://example.com/path?q=1","http://8.8.8.8/","HTTPS://EXAMPLE.COM/",
      "http://example.com:80/","https://example.com:443/","https://sub.example.com./x",
      "https://[2606:4700:4700::1111]/","https://[::ffff:8.8.8.8]/","https://example.com/a%20b"};
    for(size_t i=0;i<sizeof(candidates)/sizeof(candidates[0]);i++)expect_target(candidates[i],true);
    vr_egress_target t;vr_egress_rejection e;
    const char embedded[]="https://example.com/\0other";
    CHECK(!vr_egress_target_candidate(embedded,sizeof(embedded)-1U,&t,&e));
    char huge[VR_EGRESS_URL_LIMIT+2U];memset(huge,'a',sizeof(huge));CHECK(!vr_egress_target_candidate(huge,sizeof(huge),&t,&e));

    const char *dns="https://example.com/";
    CHECK(vr_egress_target_candidate(dns,strlen(dns),&t,&e));
    struct sockaddr_storage answers[]={address("2606:4700:4700::1111",443U),address("8.8.8.8",443U)},selected;
    CHECK(vr_egress_validate_answers(&t,answers,2,&selected,&e)&&selected.ss_family==AF_INET6);
    answers[1]=address("127.0.0.1",443U);
    CHECK(!vr_egress_validate_answers(&t,answers,2,&selected,&e)&&selected.ss_family==0);
    answers[0]=address("10.0.0.1",443U);answers[1]=address("8.8.8.8",443U);
    CHECK(!vr_egress_validate_answers(&t,answers,2,&selected,&e));
    answers[0]=address("8.8.8.8",80U);
    CHECK(!vr_egress_validate_answers(&t,answers,1,&selected,&e));
    CHECK(!vr_egress_validate_answers(&t,answers,0,&selected,&e));
    CHECK(!vr_egress_validate_answers(&t,answers,VR_EGRESS_ADDRESS_LIMIT+1U,&selected,&e));
    answers[0]=address("8.8.8.8",443U);
    t.port=80;
    CHECK(!vr_egress_validate_answers(&t,answers,1,&selected,&e));
    CHECK(vr_egress_target_candidate(dns,strlen(dns),&t,&e));strcpy(t.host,"wrong.example");
    CHECK(!vr_egress_validate_answers(&t,answers,1,&selected,&e));
    const char *ip="https://8.8.8.8/";
    CHECK(vr_egress_target_candidate(ip,strlen(ip),&t,&e));
    CHECK(vr_egress_validate_answers(&t,answers,1,&selected,&e));
    answers[0]=address("1.1.1.1",443U);CHECK(!vr_egress_validate_answers(&t,answers,1,&selected,&e));
    answers[0]=address("::ffff:8.8.8.8",443U);CHECK(!vr_egress_validate_answers(&t,answers,1,&selected,&e));

    vr_egress_request r;
    const char *minimal="{\"url\":\"https://example.com/\"}";
    CHECK(vr_egress_request_candidate(minimal,strlen(minimal),&r,&e));
    CHECK(r.timeout_seconds==20&&r.max_bytes==500000&&r.redirects==5&&r.headers_count==2);
    const char *custom="{\"url\":\"https://example.com/\",\"timeout\":0.1,\"max_bytes\":1,\"redirects\":0,"
        "\"headers\":{\"Cookie\":\"secret\",\"Authorization\":\"secret\",\"X-Videoroll-Internal-Token\":\"secret\","
        "\"X-Forwarded-For\":\"127.0.0.1\",\"Host\":\"bad.test\",\"X-Api-Key\":\"secret\",\"Accept-Language\":\" zh-CN \"}}";
    CHECK(vr_egress_request_candidate(custom,strlen(custom),&r,&e));
    CHECK(r.timeout_seconds==0.1&&r.max_bytes==1&&r.redirects==0&&r.headers_count==3&&!strcmp(r.headers[2].name,"accept-language")&&!strcmp(r.headers[2].value,"zh-CN"));
    for(size_t i=0;i<r.headers_count;i++)CHECK(!strstr(r.headers[i].value,"secret"));
    expect_request("{}",422);expect_request("[]",422);expect_request("{broken",422);
    expect_request("{\"url\":null}",422);expect_request("{\"url\":\"\"}",422);
    expect_request("{\"url\":\"http://127.0.0.1/\"}",403);
    expect_request("{\"url\":\"https://example.com/\",\"url\":\"http://127.0.0.1/\"}",422);
    expect_request("{\"url\":\"https://example.com/\",\"timeout\":61}",422);
    expect_request("{\"url\":\"https://example.com/\",\"timeout\":0.099}",422);
    expect_request("{\"url\":\"https://example.com/\",\"timeout\":\"20\"}",422);
    expect_request("{\"url\":\"https://example.com/\",\"max_bytes\":2000001}",422);
    expect_request("{\"url\":\"https://example.com/\",\"max_bytes\":0}",422);
    expect_request("{\"url\":\"https://example.com/\",\"max_bytes\":1.0}",422);
    expect_request("{\"url\":\"https://example.com/\",\"redirects\":6}",422);
    expect_request("{\"url\":\"https://example.com/\",\"redirects\":-1}",422);
    expect_request("{\"url\":\"https://example.com/\",\"headers\":null}",422);
    expect_request("{\"url\":\"https://example.com/\",\"headers\":{\"X-Unknown\":2}}",422);
    expect_request("{\"url\":\"https://example.com/\",\"headers\":{\"X-Test\":\"one\\r\\ntwo\"}}",403);
    expect_request("{\"url\":\"https://example.com/\",\"headers\":{\"Accept\":\"a\",\"accept\":\"b\"}}",403);
    expect_request("{\"url\":\"https://example.com/\",\"timeout\":60,\"max_bytes\":2000000,\"redirects\":5}",0);
    char body[VR_EGRESS_BODY_LIMIT+1U];memset(body,' ',sizeof(body));
    CHECK(!vr_egress_request_candidate(body,sizeof(body),&r,&e)&&e.status==413);
    puts("PASS offline egress IPv4/IPv6/transition deny policy, strict URL candidates, all-answer/literal validation and pure JSON/header bounds");
    return 0;
}
