#ifndef VR_PRIVATE_EGRESS_PINNED_CURL_H
#define VR_PRIVATE_EGRESS_PINNED_CURL_H

#include "videoroll/egress_policy.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TRANSPORT_HEADER_MAX (128U*1024U)

static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+(int64_t)(t.tv_nsec/1000000L);
}

static bool same_peer(const struct sockaddr_storage *a,const struct sockaddr_storage *b){
    if(!a||!b||a->ss_family!=b->ss_family)return false;
    if(a->ss_family==AF_INET){
        struct sockaddr_in x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin_port==y.sin_port&&x.sin_addr.s_addr==y.sin_addr.s_addr;
    }
    if(a->ss_family==AF_INET6){
        struct sockaddr_in6 x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin6_port==y.sin6_port&&!x.sin6_scope_id&&!y.sin6_scope_id&&
            !memcmp(&x.sin6_addr,&y.sin6_addr,sizeof(x.sin6_addr));
    }
    return false;
}

/* Shared exact pin/peer primitives. B126 caller retains its own lifecycle;
 * RSS has a separately reviewed fixed-purpose body/status policy. */
static curl_socket_t pinned_socket(const struct sockaddr_storage *pin,unsigned *sockets,
    curl_socket_t *owned_fd,curlsocktype purpose,struct curl_sockaddr *a){
    if(purpose!=CURLSOCKTYPE_IPCXN||!a||
       a->socktype!=SOCK_STREAM||(a->protocol!=0&&a->protocol!=IPPROTO_TCP))
        return CURL_SOCKET_BAD;
    struct sockaddr_storage addr={0};
    size_t expect=a->family==AF_INET?sizeof(struct sockaddr_in):
        a->family==AF_INET6?sizeof(struct sockaddr_in6):0U;
    if(!expect||(size_t)a->addrlen!=expect)return CURL_SOCKET_BAD;
    memcpy(&addr,&a->addr,expect);
    if(!vr_egress_public_address(&addr)||!same_peer(pin,&addr))return CURL_SOCKET_BAD;
    if(*sockets!=0U)return CURL_SOCKET_BAD; /* no replacement connection */
    int fd=socket(a->family,SOCK_STREAM|SOCK_CLOEXEC,IPPROTO_TCP);
    if(fd<0)return CURL_SOCKET_BAD;
    ++*sockets;*owned_fd=(curl_socket_t)fd;
    return *owned_fd;
}

static bool pinned_peer(CURL *curl,const vr_egress_target *target,
    const struct sockaddr_storage *pin,unsigned sockets,curl_socket_t fd,
    unsigned expected_status,struct sockaddr_storage *peer){
    char *ip=NULL,*effective=NULL;
    long port=0,verify=-1,status=0;
    if(sockets!=1U||
       curl_easy_getinfo(curl,CURLINFO_PRIMARY_IP,&ip)!=CURLE_OK||!ip||
       curl_easy_getinfo(curl,CURLINFO_PRIMARY_PORT,&port)!=CURLE_OK||port!=target->port||
       curl_easy_getinfo(curl,CURLINFO_EFFECTIVE_URL,&effective)!=CURLE_OK||!effective||
       strcmp(effective,target->canonical_url)||
       curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK||status!=(long)expected_status)
        return false;
    if(target->https&&
       (curl_easy_getinfo(curl,CURLINFO_SSL_VERIFYRESULT,&verify)!=CURLE_OK||verify!=0))
        return false;
    memset(peer,0,sizeof(*peer));
    struct sockaddr_in v4={.sin_family=AF_INET,.sin_port=htons(target->port)};
    struct sockaddr_in6 v6={.sin6_family=AF_INET6,.sin6_port=htons(target->port)};
    if(inet_pton(AF_INET,ip,&v4.sin_addr)==1)memcpy(peer,&v4,sizeof(v4));
    else if(inet_pton(AF_INET6,ip,&v6.sin6_addr)==1)memcpy(peer,&v6,sizeof(v6));
    else return false;
    struct sockaddr_storage kernel={0};socklen_t n=sizeof(kernel);
    if(fd==CURL_SOCKET_BAD||getpeername(fd,(struct sockaddr *)&kernel,&n)!=0||
       n!=(socklen_t)(kernel.ss_family==AF_INET?sizeof(struct sockaddr_in):
                      kernel.ss_family==AF_INET6?sizeof(struct sockaddr_in6):0U))return false;
    return vr_egress_public_address(peer)&&same_peer(pin,peer)&&same_peer(peer,&kernel);
}

static bool fixed_resolve_list(const vr_egress_target *target,
    const struct sockaddr_storage *pin,struct curl_slist **resolved){
    if(target->literal)return true;
    char ip[INET6_ADDRSTRLEN],entry[384];
    const void *addr=NULL;
    if(pin->ss_family==AF_INET)addr=&((const struct sockaddr_in *)pin)->sin_addr;
    else if(pin->ss_family==AF_INET6)addr=&((const struct sockaddr_in6 *)pin)->sin6_addr;
    if(!addr||!inet_ntop(pin->ss_family,addr,ip,sizeof(ip)))return false;
    int n=snprintf(entry,sizeof(entry),"%s:%u:%s%s%s",target->host,(unsigned)target->port,
        pin->ss_family==AF_INET6?"[":"",ip,pin->ss_family==AF_INET6?"]":"");
    return n>=0&&(size_t)n<sizeof(entry)&&(*resolved=curl_slist_append(NULL,entry))!=NULL;
}
static bool header_name_byte(unsigned char ch){
    return (ch>='0'&&ch<='9')||(ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||
      (ch&&strchr("!#$%&'*+-.^_`|~",(int)ch)!=NULL);
}

#endif
