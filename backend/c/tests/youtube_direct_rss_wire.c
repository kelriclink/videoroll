#define _POSIX_C_SOURCE 200809L
#include "youtube_direct_rss_transport.h"
#include <arpa/inet.h>
#include <assert.h>
#include <curl/curl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CHANNEL "UC0123456789012345678901"
#define URL "https://www.youtube.com/feeds/videos.xml?channel_id=" CHANNEL
static struct sockaddr_in kernel_peer;
static long tls_status, http_status;
static int fixture_getinfo(CURL *curl,CURLINFO info,...){
    (void)curl;va_list v;va_start(v,info);
    switch(info){
        case CURLINFO_PRIMARY_IP: *va_arg(v,char **)="8.8.8.8";break;
        case CURLINFO_PRIMARY_PORT: *va_arg(v,long *)=443;break;
        case CURLINFO_EFFECTIVE_URL: *va_arg(v,char **)=URL;break;
        case CURLINFO_RESPONSE_CODE: *va_arg(v,long *)=http_status;break;
        case CURLINFO_SSL_VERIFYRESULT: *va_arg(v,long *)=tls_status;break;
        default: assert(false);
    }
    va_end(v);return CURLE_OK;
}
static int fixture_peer(int fd,struct sockaddr *out,socklen_t *length){
    assert(fd==123&&*length>=sizeof(kernel_peer));
    memcpy(out,&kernel_peer,sizeof(kernel_peer));*length=sizeof(kernel_peer);return 0;
}
/* Substitute metadata only in this test translation unit. It never dials. */
#undef curl_easy_getinfo
#define curl_easy_getinfo fixture_getinfo
#define getpeername fixture_peer
#include "youtube_rss_wire.h"

static size_t header(rss_connection *c,const char *value){
    char copy[100];assert(strlen(value)<sizeof(copy));strcpy(copy,value);
    return rss_header(copy,1,strlen(copy),c);
}
static bool deny(void *ignored){(void)ignored;return false;}
static rss_connection connection(const vr_egress_target *target,const struct sockaddr_storage *pin,long status){
    http_status=status;
    return (rss_connection){.target=*target,.pin=*pin,.deadline=now_ms()+15000,.sockets=1,.fd=123,.explicit_framing=true};
}
int main(void){
    (void)rss_exchange; /* No call to curl_easy_perform in this fixture. */
    vr_youtube_subscription_intent intent={.phase=VR_SUB_RSS,.canonical_type="channel",.canonical_id=CHANNEL,.derived_url=URL};
    vr_egress_target target={0};assert(rss_target(&intent,&target));
    intent.phase=VR_SUB_PRIMARY;assert(!rss_target(&intent,&target));intent.phase=VR_SUB_RSS;
    strcpy(intent.derived_url,URL "&extra=x");assert(!rss_target(&intent,&target));strcpy(intent.derived_url,URL);
    intent.canonical_id[3]='&';assert(!rss_target(&intent,&target));
    struct sockaddr_storage pin={0};
    kernel_peer=(struct sockaddr_in){.sin_family=AF_INET,.sin_port=htons(443)};
    assert(inet_pton(AF_INET,"8.8.8.8",&kernel_peer.sin_addr)==1);memcpy(&pin,&kernel_peer,sizeof(kernel_peer));
    struct curl_sockaddr address={.family=AF_INET,.socktype=SOCK_STREAM,.protocol=IPPROTO_TCP,.addrlen=sizeof(kernel_peer)};
    struct sockaddr_in wrong=kernel_peer;wrong.sin_port=htons(444);memcpy(&address.addr,&wrong,sizeof(wrong));
    unsigned sockets=0;curl_socket_t fd=CURL_SOCKET_BAD;
    assert(pinned_socket(&pin,&sockets,&fd,CURLSOCKTYPE_IPCXN,&address)==CURL_SOCKET_BAD&&!sockets);
    wrong=kernel_peer;assert(inet_pton(AF_INET,"127.0.0.1",&wrong.sin_addr)==1);memcpy(&address.addr,&wrong,sizeof(wrong));
    assert(pinned_socket(&pin,&sockets,&fd,CURLSOCKTYPE_IPCXN,&address)==CURL_SOCKET_BAD&&!sockets);
    memcpy(&address.addr,&kernel_peer,sizeof(kernel_peer));sockets=1;
    assert(pinned_socket(&pin,&sockets,&fd,CURLSOCKTYPE_IPCXN,&address)==CURL_SOCKET_BAD&&sockets==1);
    rss_connection c=connection(&target,&pin,200);c.allow_socket=deny;c.sockets=0;
    assert(rss_socket(&c,CURLSOCKTYPE_IPCXN,&address)==CURL_SOCKET_BAD&&c.unsafe&&!c.sockets);
    const char *ok="HTTP/1.1 200 OK\r\n",*cl="Content-Length: 0\r\n",*end="\r\n",*te="Transfer-Encoding: chunked\r\n";
    c=connection(&target,&pin,200);assert(header(&c,ok)&&header(&c,cl)&&header(&c,end)&&c.final&&!c.unsafe);
    assert(!header(&c,"Trailer: unexpected\r\n")&&c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,ok)&&header(&c,te)&&header(&c,end)&&c.final&&!c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,ok)&&!header(&c,end)&&c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,ok)&&header(&c,cl)&&!header(&c,cl)&&c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,ok)&&header(&c,te)&&!header(&c,cl)&&c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,ok)&&!header(&c,"Transfer-Encoding: gzip, chunked\r\n")&&c.unsafe);
    c=connection(&target,&pin,204);assert(header(&c,"HTTP/1.1 204 No Content\r\n")&&header(&c,end)&&c.final);
    c=connection(&target,&pin,204);assert(header(&c,"HTTP/1.1 204 No Content\r\n")&&header(&c,cl)&&!header(&c,end)&&c.unsafe);
    c=connection(&target,&pin,200);assert(header(&c,"HTTP/1.1 103 Early Hints\r\n")&&header(&c,cl)&&!header(&c,end)&&c.unsafe);
    c=connection(&target,&pin,200);tls_status=1;assert(header(&c,ok)&&header(&c,cl)&&!header(&c,end)&&c.unsafe);
    c=connection(&target,&pin,200);tls_status=0;kernel_peer.sin_port=htons(444);
    assert(header(&c,ok)&&header(&c,cl)&&!header(&c,end)&&c.unsafe);
    kernel_peer.sin_port=htons(443);c=connection(&target,&pin,302);
    assert(header(&c,"HTTP/1.1 302 Found\r\n")&&header(&c,"Location: https://example.invalid\r\n")&&
        !header(&c,end)&&c.final&&c.header_stop&&!c.unsafe);
    puts("direct RSS wire: canonical target, pin/peer, lease gate, TLS witness and framing checks passed");
    return 0;
}
