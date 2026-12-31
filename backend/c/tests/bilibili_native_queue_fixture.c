#define _GNU_SOURCE
#include "videoroll/bilibili_native_queue.h"
#include <arpa/inet.h>
#include <assert.h>
#include <curl/curl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned port;
static bool separate(const char *a,const char *b){
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
}
static curl_socket_t socket_local(void *context,curlsocktype purpose,struct curl_sockaddr *a){
    (void)context;
    if(!a||purpose!=CURLSOCKTYPE_IPCXN||a->family!=AF_INET||a->socktype!=SOCK_STREAM||
       a->addrlen!=sizeof(struct sockaddr_in))return CURL_SOCKET_BAD;
    struct sockaddr_in in;memcpy(&in,&a->addr,sizeof(in));
    if(in.sin_addr.s_addr!=htonl(INADDR_LOOPBACK)||in.sin_port!=htons((uint16_t)port))return CURL_SOCKET_BAD;
    return socket(a->family,a->socktype,a->protocol);
}
CURLcode __real_curl_easy_perform(CURL *);
CURLcode __wrap_curl_easy_perform(CURL *c){
    char *url=NULL,local[65536];
    const char *const allowed[]={"https://member.bilibili.com/","https://fixture.bilivideo.com/","https://api.bilibili.com/"};
    assert(curl_easy_getinfo(c,CURLINFO_EFFECTIVE_URL,&url)==CURLE_OK&&url);
    const char *path=NULL;
    for(size_t i=0;i<sizeof(allowed)/sizeof(*allowed);i++){
        size_t n=strlen(allowed[i]);if(!strncmp(url,allowed[i],n))path=url+n;
    }
    assert(path);int n=snprintf(local,sizeof(local),"http://127.0.0.1:%u/%s",port,path);
    assert(n>0&&(size_t)n<sizeof(local));
    assert(curl_easy_setopt(c,CURLOPT_URL,local)==CURLE_OK);
    assert(curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"http")==CURLE_OK);
    assert(curl_easy_setopt(c,CURLOPT_OPENSOCKETFUNCTION,socket_local)==CURLE_OK);
    assert(curl_easy_setopt(c,CURLOPT_PROXY,"")==CURLE_OK);
    return __real_curl_easy_perform(c);
}

int main(int argc,char **argv){
    assert(argc==4||argc==5);
    struct if_nameindex *ifs=if_nameindex();
    assert(ifs&&ifs[0].if_name&&!strcmp(ifs[0].if_name,"lo")&&!ifs[1].if_name);
    if_freenameindex(ifs);
    assert(separate("/proc/self/ns/net","/proc/1/ns/net")&&separate("/proc/self/ns/mnt","/proc/1/ns/mnt"));
    assert(!strncmp(argv[1],"postgresql://postgres:",22)&&strstr(argv[1],"@localhost/postgres?host=%2Ftmp%2Fvr-bili-native-"));
    port=(unsigned)strtoul(argv[3],NULL,10);assert(port&&port<65536U);
    vr_error error={0};vr_db_pool *db=NULL;bool worked=false;
    assert(vr_db_pool_open(argv[1],1,3,&db,&error));
    vr_config cfg={.native_bilibili_allowed=true,.native_bilibili_subtitles=true,.storage_root=argv[2],.ffprobe_binary="/usr/bin/ffprobe"};
    assert(argc==4||!strcmp(argv[4],"subtitles")||!strcmp(argv[4],"p2"));
    bool ok=argc==4?vr_bilibili_native_tick(db,&cfg,NULL,&worked,&error):
        !strcmp(argv[4],"p2")?vr_bili_p2_native_tick(db,&cfg,NULL,&worked,&error):vr_bili_subtitle_native_tick(db,&cfg,NULL,&worked,&error);
    printf("%d\n",worked);
    if(!ok)fprintf(stderr,"%s\n",error.message);
    vr_db_pool_close(db);return ok?0:1;
}
