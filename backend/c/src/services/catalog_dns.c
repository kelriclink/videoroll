#define _GNU_SOURCE
#include "videoroll/catalog_dns.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static bool hostname_valid(const char *host) {
    size_t n=host?strlen(host):0;
    if(!n||n>253U)return false;
    for(size_t i=0;i<n;++i) {
        unsigned char c=(unsigned char)host[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='.'))return false;
    }
    return true;
}
bool vr_catalog_numeric(const char *host,vr_catalog_address *out) {
    memset(out,0,sizeof(*out));
    if(inet_pton(AF_INET,host,out->bytes)==1){out->family=4U;return true;}
    if(inet_pton(AF_INET6,host,out->bytes)==1){out->family=6U;return true;}
    return false;
}
bool vr_catalog_address_equal(const vr_catalog_address *a,const vr_catalog_address *b) {
    return a->family==b->family&&!memcmp(a->bytes,b->bytes,a->family==4U?4U:16U);
}
bool vr_catalog_public(const vr_catalog_address *a) {
    const unsigned char *o=a->bytes;
    if(a->family==4U)return o[0]>0&&o[0]<224&&o[0]!=10&&o[0]!=127&&
      !(o[0]==169&&o[1]==254)&&!(o[0]==172&&o[1]>=16&&o[1]<=31)&&
      !(o[0]==192&&o[1]==168)&&!(o[0]==100&&o[1]>=64&&o[1]<=127)&&
      !(o[0]==192&&o[1]==0&&(o[2]==0||o[2]==2))&&!(o[0]==192&&o[1]==88&&o[2]==99)&&
      !(o[0]==198&&(o[1]==18||o[1]==19))&&!(o[0]==198&&o[1]==51&&o[2]==100)&&
      !(o[0]==203&&o[1]==0&&o[2]==113);
    if(a->family==6U)return (o[0]&0xe0U)==0x20U&&
      !(o[0]==0x20&&o[1]==0x01&&o[2]==0x0d&&o[3]==0xb8);
    return false;
}
static bool number(const char *s,unsigned long max,unsigned long *out) {
    if(!s||!*s)return false;
    unsigned long v=0;
    for(;*s;++s){if(*s<'0'||*s>'9'||v>(max-(unsigned long)(*s-'0'))/10UL)return false;v=v*10UL+(unsigned long)(*s-'0');}
    if(!v)return false;
    *out=v;return true;
}
static bool child_write(const void *bytes,size_t n) {
    const unsigned char *p=bytes;
    while(n){ssize_t got=write(STDOUT_FILENO,p,n);if(got<0&&errno==EINTR)continue;
        if(got<=0)return false;p+=(size_t)got;n-=(size_t)got;}
    return true;
}
int vr_catalog_dns_child(const char *host,const char *port,const char *parent) {
    unsigned long p,pid;
    if(!hostname_valid(host)||!number(port,65535UL,&p)||!number(parent,2147483647UL,&pid))return 2;
    /* Set parent-death before checking race; no worker or DB state in this
     * executable. Resolver-only command exits after one fixed frame. */
    if(prctl(PR_SET_PDEATHSIG,SIGKILL)!=0||getppid()!=(pid_t)pid)return 2;
    vr_catalog_addresses frame={.result=VR_CATALOG_DNS_FAILED};
    struct addrinfo hints={.ai_family=AF_UNSPEC,.ai_socktype=SOCK_STREAM,.ai_protocol=IPPROTO_TCP,.ai_flags=AI_NUMERICSERV};
    struct addrinfo *answers=NULL;
    if(getaddrinfo(host,port,&hints,&answers)==0) {
        frame.result=VR_CATALOG_DNS_OK;
        for(const struct addrinfo *a=answers;a;a=a->ai_next){
            vr_catalog_address item={0};
            if(a->ai_family==AF_INET&&a->ai_addr&&a->ai_addrlen==sizeof(struct sockaddr_in)){
                const struct sockaddr_in *v=(const struct sockaddr_in *)a->ai_addr;
                if(ntohs(v->sin_port)!=(uint16_t)p){frame.result=VR_CATALOG_DNS_RESTRICTED;break;}
                item.family=4U;memcpy(item.bytes,&v->sin_addr,4U);
            }else if(a->ai_family==AF_INET6&&a->ai_addr&&a->ai_addrlen==sizeof(struct sockaddr_in6)){
                const struct sockaddr_in6 *v=(const struct sockaddr_in6 *)a->ai_addr;
                if(ntohs(v->sin6_port)!=(uint16_t)p||v->sin6_scope_id){frame.result=VR_CATALOG_DNS_RESTRICTED;break;}
                item.family=6U;memcpy(item.bytes,&v->sin6_addr,16U);
            }else{frame.result=VR_CATALOG_DNS_RESTRICTED;break;}
            if(!vr_catalog_public(&item)){frame.result=VR_CATALOG_DNS_RESTRICTED;break;}
            bool seen=false;
            for(uint32_t i=0;i<frame.count;++i)if(vr_catalog_address_equal(&frame.addresses[i],&item)){seen=true;break;}
            if(seen)continue;
            if(frame.count==VR_CATALOG_DNS_MAX){frame.result=VR_CATALOG_DNS_EXCESS;break;}
            frame.addresses[frame.count++]=item;
        }
        if(!frame.count&&frame.result==VR_CATALOG_DNS_OK)frame.result=VR_CATALOG_DNS_EMPTY;
    }
    if(answers)freeaddrinfo(answers);
    if(frame.result!=VR_CATALOG_DNS_OK){frame.count=0;memset(frame.addresses,0,sizeof(frame.addresses));}
    return child_write(&frame,sizeof(frame))?0:2;
}
static int64_t now_ms(void) {
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)!=0)return -1;
    return (int64_t)ts.tv_sec*1000LL+(int64_t)ts.tv_nsec/1000000LL;
}
static bool alive(const atomic_bool *cancel,int64_t end) {
    int64_t now=now_ms();return now>=0&&now<end&&(!cancel||!atomic_load(cancel));
}
/* 1 reaped, 0 still owned, -1 ownership uncertain (never signal). */
static int reap(pid_t pid,int *status,bool blocking) {
    pid_t n;
    do n=waitpid(pid,status,blocking?0:WNOHANG);while(n<0&&errno==EINTR);
    return n==pid?1:n==0?0:-1;
}
bool vr_catalog_dns_resolve(const char *host,uint16_t port,const atomic_bool *cancel,vr_catalog_addresses *out) {
    memset(out,0,sizeof(*out));
    if(!hostname_valid(host)||!port)return false;
    int64_t start=now_ms();if(start<0)return false;
    int64_t end=start+5000LL;
    struct sigaction current;
    if(!alive(cancel,end)||sigaction(SIGCHLD,NULL,&current)!=0||
       current.sa_handler!=SIG_DFL||(current.sa_flags&SA_NOCLDWAIT))return false;
    int p[2];if(pipe2(p,O_CLOEXEC)!=0)return false;
    /* Never accidentally dup/close stdio if a service inherited closed FDs. */
    for(size_t i=0;i<2U;++i)if(p[i]<3){int replacement=fcntl(p[i],F_DUPFD_CLOEXEC,3);
        if(replacement<0){close(p[0]);close(p[1]);return false;}close(p[i]);p[i]=replacement;}
    int flags=fcntl(p[0],F_GETFL);
    if(flags<0||fcntl(p[0],F_SETFL,flags|O_NONBLOCK)!=0){close(p[0]);close(p[1]);return false;}
    posix_spawn_file_actions_t actions;
    if(posix_spawn_file_actions_init(&actions)!=0){close(p[0]);close(p[1]);return false;}
    bool setup=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0)==0&&
        posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0)==0&&
        posix_spawn_file_actions_adddup2(&actions,p[1],STDOUT_FILENO)==0&&
        posix_spawn_file_actions_addclosefrom_np(&actions,3)==0;
    char portstr[6],parentstr[24];
    (void)snprintf(portstr,sizeof(portstr),"%u",(unsigned)port);
    (void)snprintf(parentstr,sizeof(parentstr),"%ld",(long)getpid());
    char *const argv[]={(char *)"videoroll-c",(char *)"internal-catalog-resolve",(char *)host,portstr,parentstr,NULL};
    char *const envp[]={NULL};pid_t pid=-1;
    int spawn_error=setup?posix_spawn(&pid,"/proc/self/exe",&actions,NULL,argv,envp):EINVAL;
    posix_spawn_file_actions_destroy(&actions);close(p[1]);
    if(spawn_error!=0||pid<=0){close(p[0]);return false;}
    unsigned char raw[sizeof(*out)+1U];size_t n=0;bool eof=false;int reaped=0;
    int status=0;
    while(alive(cancel,end)&&n<sizeof(raw)){
        if(!eof){struct pollfd fd={.fd=p[0],.events=POLLIN|POLLHUP};
            int rc=poll(&fd,1,30);
            if(rc<0&&errno==EINTR)continue;
            if(rc<0)break;
            if(rc>0){ssize_t got=read(p[0],raw+n,sizeof(raw)-n);
                if(got>0)n+=(size_t)got;
                else if(got==0)eof=true;
                else if(errno!=EAGAIN&&errno!=EINTR)break;
            }
        }else{struct timespec pause={.tv_nsec=10000000L};(void)nanosleep(&pause,NULL);}
        if(!reaped)reaped=reap(pid,&status,false);
        if(reaped<0||(reaped>0&&eof))break;
    }
    close(p[0]);
    /* Own child only, never signal a PID after waitpid has reaped it. */
    if(!reaped){reaped=reap(pid,&status,false);if(!reaped){(void)kill(pid,SIGKILL);reaped=reap(pid,&status,true);}}
    if(reaped!=1||!eof||n!=sizeof(*out)||!WIFEXITED(status)||WEXITSTATUS(status)!=0||!alive(cancel,end))return false;
    memcpy(out,raw,sizeof(*out));
    if(out->result>VR_CATALOG_DNS_EMPTY||out->count>VR_CATALOG_DNS_MAX)return false;
    if(out->result!=VR_CATALOG_DNS_OK)return out->count==0U;
    if(!out->count)return false;
    for(uint32_t i=0;i<out->count;++i){
        if(!vr_catalog_public(&out->addresses[i]))return false;
        for(uint32_t j=0;j<i;++j)if(vr_catalog_address_equal(&out->addresses[j],&out->addresses[i]))return false;
    }
    return true;
}
