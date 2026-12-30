#define _GNU_SOURCE
#include "videoroll/download_reuse.h"
#include "videoroll/publish_bili_native.h"
#include "videoroll/publish_review.h"
#include "../src/services/bili_worker_credential_sink.h"
#include <assert.h>
#include <curl/curl.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(NDEBUG) || !defined(VR_TEST_ONLY_PUBLISH_BILI_NATIVE)
#error Isolated fixture only
#endif

static unsigned port;
static bool mock_network;
static bool distinct_namespace(const char *self,const char *init){
    char a[128],b[128];
    ssize_t x=readlink(self,a,sizeof(a)),y=readlink(init,b,sizeof(b));
    return x>0 && y>0 && x<(ssize_t)sizeof(a) && y<(ssize_t)sizeof(b) && (x!=y || memcmp(a,b,(size_t)x));
}
bool vr_bili_native_fixture_no_network(void){
    struct if_nameindex *interfaces=if_nameindex();
    if(!interfaces)return false;
    bool ok=interfaces[0].if_name && !strcmp(interfaces[0].if_name,"lo") && !interfaces[1].if_name;
    if_freenameindex(interfaces);
    return ok && distinct_namespace("/proc/self/ns/net","/proc/1/ns/net") &&
        distinct_namespace("/proc/self/ns/mnt","/proc/1/ns/mnt");
}

/* This binary owns these link-time substitutes; no real credential reader
 * or review adapter is invoked. Existing wire/DB code remains unchanged. */
int __wrap_vr_bili_worker_consume_credential(vr_db_pool *db,const vr_config *cfg,const char *marker,const char *account,
    const char *fingerprint,const char *binding,vr_bili_worker_credential_consumer consume,void *ctx,vr_error *e){
    (void)db;(void)cfg;(void)marker;
    const char cookie[]="SESSDATA=synthetic-value; bili_jct=0123456789abcdef0123456789abcdef";
    const char csrf[]="0123456789abcdef0123456789abcdef";
    const char digest[]="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    assert(mock_network && !account && !fingerprint && (!binding || !strcmp(binding,digest)));
    return consume(ctx,cookie,strlen(cookie),csrf,strlen(csrf),digest,e)?200:409;
}
int __wrap_vr_publish_review_ensure_approved(vr_db_pool *db,const char *root,const char *task,const char *snapshot,
    const atomic_bool *c,vr_review_transport transport,void *context,vr_error *e){
    (void)db;(void)root;(void)task;(void)snapshot;(void)c;(void)e;
    assert(mock_network && !transport && !context);
    return 200;
}

CURLcode __real_curl_easy_perform(CURL *);
static curl_socket_t open_loopback(void *context,curlsocktype purpose,struct curl_sockaddr *address){
    (void)context;
    if(!mock_network||purpose!=CURLSOCKTYPE_IPCXN||address->family!=AF_INET||
       address->socktype!=SOCK_STREAM||address->addrlen!=sizeof(struct sockaddr_in))return CURL_SOCKET_BAD;
    struct sockaddr_in target;
    memcpy(&target,&address->addr,sizeof(target));
    if(target.sin_addr.s_addr!=htonl(INADDR_LOOPBACK)||target.sin_port!=htons((uint16_t)port))return CURL_SOCKET_BAD;
    return socket(address->family,address->socktype,address->protocol);
}
CURLcode __wrap_curl_easy_perform(CURL *easy){
    static const char member[]="https://member.bilibili.com/";
    static const char upos[]="https://fixture.bilivideo.com/";
    char *url=NULL,local[4096];
    assert(mock_network && curl_easy_getinfo(easy,CURLINFO_EFFECTIVE_URL,&url)==CURLE_OK && url);
    const char *path=!strncmp(url,member,sizeof(member)-1U)?url+sizeof(member)-1U:
        !strncmp(url,upos,sizeof(upos)-1U)?url+sizeof(upos)-1U:NULL;
    assert(path);
    int n=snprintf(local,sizeof(local),"http://127.0.0.1:%u/%s",port,path);
    assert(n>0 && (size_t)n<sizeof(local));
    assert(curl_easy_setopt(easy,CURLOPT_URL,local)==CURLE_OK);
    assert(curl_easy_setopt(easy,CURLOPT_PROTOCOLS_STR,"http")==CURLE_OK);
    assert(curl_easy_setopt(easy,CURLOPT_OPENSOCKETFUNCTION,open_loopback)==CURLE_OK);
    assert(curl_easy_setopt(easy,CURLOPT_PROXY,"")==CURLE_OK);
    assert(curl_easy_setopt(easy,CURLOPT_FOLLOWLOCATION,0L)==CURLE_OK);
    return __real_curl_easy_perform(easy);
}

static bool creator(void *ctx,const vr_bili_worker_view *v,const char *binding,const char *meta,
    const atomic_bool *cancel,vr_error *e){
    (void)ctx;(void)cancel;(void)e;
    assert(mock_network && v->parts==1U && !v->account && strlen(binding)==64U && strstr(meta,"Synthetic P1"));
    return true;
}
static bool media(void *ctx,int fd,const struct stat *st,const atomic_bool *cancel,vr_error *e){
    (void)ctx;(void)cancel;(void)e;
    char body[13];
    return st->st_size==13 && pread(fd,body,sizeof(body),0)==13 && !memcmp(body,"fixture-media",sizeof(body));
}
static bool rendered_media(void *ctx,int fd,const struct stat *st,const atomic_bool *cancel,vr_error *e){
    (void)ctx;(void)cancel;
    vr_video_probe probe={0};
    return st->st_size>32 && vr_probe_video_controlled("/usr/bin/ffprobe",fd,&probe,NULL,NULL,e) &&
        probe.width==320U && probe.height==180U && probe.has_audio &&
        probe.duration_seconds>=2.9 && probe.duration_seconds<=3.2;
}

int main(int argc,char **argv){
    assert(argc==9 || (argc==10 && !strcmp(argv[9],"--rendered-media")));
    mock_network=vr_bili_native_fixture_no_network();
    assert(mock_network);
    const char *url=argv[1];
    assert(!strncmp(url,"postgresql://postgres:",22U) && strstr(url,"@localhost/postgres?host=%2Ftmp%2Fvr-bili-native-"));
    char *end=NULL;unsigned long value=strtoul(argv[3],&end,10);
    assert(end && !*end && value>0 && value<65536);
    port=(unsigned)value;
    vr_error e={0};vr_db_pool *db=NULL;
    assert(vr_db_pool_open(url,2,3,&db,&e));
    vr_config cfg={.native_bilibili_allowed=true,.storage_root=argv[2]};
    vr_bili_worker_item item={.task=argv[5],.workflow=argv[6],.job=argv[7],.lease_token=argv[8],.generation=1};
    vr_bili_worker_wire_prerequisites ops={.creator_verify=creator,.video_probe=argc==10?rendered_media:media};
    assert(vr_bili_worker_wire_bridge_draft(db,&cfg,argv[4],&item,&ops,NULL,&e)==VR_BILI_BRIDGE_HELD);
    vr_error_clear(&e);
    vr_bili_worker_bridge_result outcome=vr_publish_bili_native_execute(db,&cfg,argv[4],&item,&ops,NULL,&e);
    printf("%d\n",(int)outcome);
    if(outcome!=VR_BILI_BRIDGE_CONFIRMED_SETTLED && e.message[0])fprintf(stderr,"%s\n",e.message);
    vr_db_pool_close(db);
    return 0;
}
