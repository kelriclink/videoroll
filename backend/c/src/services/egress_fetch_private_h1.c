#define _GNU_SOURCE
#include "videoroll/egress_fetch_validate_only.h"
#include "videoroll/auth.h"
#include "videoroll/config.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Private, inherited unnamed AF_UNIX socketpair only. No listener, dial,
 * DNS, resolver or transport. Never pass this FD from a service process. */
#define HEAD_CAP 16384U
#define BODY_CAP 32768U
static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||
       t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool owned_fd(int fd){
    struct sockaddr_un local={0},peer={0};socklen_t a=sizeof(local),b=sizeof(peer);
    struct ucred cred={0};socklen_t c=sizeof(cred);
    int type=0; socklen_t n=sizeof(type);
    return getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&n)==0&&type==SOCK_STREAM&&
        getsockname(fd,(struct sockaddr*)&local,&a)==0&&
        getpeername(fd,(struct sockaddr*)&peer,&b)==0&&
        a==sizeof(sa_family_t)&&b==sizeof(sa_family_t)&&
        local.sun_family==AF_UNIX&&peer.sun_family==AF_UNIX&&
        getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&c)==0&&c==sizeof(cred)&&
        cred.pid>1&&cred.pid==getppid()&&cred.uid==getuid()&&cred.gid==getgid();
}
/* Never restart the monotonic deadline on EINTR or partial frame. */
static int wait_fd(int fd,short events,int64_t deadline){
    for(;;){
        int64_t now=now_ms();
        if(now<0||now>=deadline)return 0;
        struct pollfd p={fd,events,0};
        int rc=poll(&p,1,(int)(deadline-now));
        if(rc<0&&errno==EINTR)continue;
        if(rc<=0)return rc;
        if(p.revents&(events|POLLHUP))return 1;
        return -1;
    }
}
static ssize_t receive(int fd,void *buf,size_t n,int64_t deadline){
    for(;;){
        int rc=wait_fd(fd,POLLIN,deadline);
        if(rc==0)return -2;
        if(rc<0)return -1;
        ssize_t got=recv(fd,buf,n,MSG_DONTWAIT);
        if(got<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        return got;
    }
}
static bool send_all(int fd,const char *buf,size_t n){
    int64_t now=now_ms();if(now<0)return false;
    while(n){
        if(wait_fd(fd,POLLOUT,now+1000)!=1)return false;
        ssize_t wrote=send(fd,buf,n,MSG_DONTWAIT|MSG_NOSIGNAL);
        if(wrote<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        if(wrote<=0)return false;
        buf+=wrote;n-=(size_t)wrote;
    }
    return true;
}
static bool reply(int fd,unsigned status,const char *detail){
    char body[256],head[256];size_t length=0;
    if(detail){
        const int n=snprintf(body,sizeof(body),"{\"detail\":\"%s\"}",detail);
        if(n<0||(size_t)n>=sizeof(body))return false;
        length=(size_t)n;
    }
    const char *reason=status==401?"Unauthorized":status==403?"Forbidden":
      status==404?"Not Found":status==405?"Method Not Allowed":status==408?"Request Timeout":
      status==413?"Payload Too Large":status==422?"Unprocessable Entity":
      status==501?"Not Implemented":status==502?"Bad Gateway":"Bad Request";
    int n=snprintf(head,sizeof(head),"HTTP/1.1 %u %s\r\nContent-Length: %zu\r\n%s%sConnection: close\r\n\r\n",
      status,reason,length,detail?"Content-Type: application/json\r\n":"",
      status==405?"Allow: POST\r\n":"");
    return n>0&&(size_t)n<sizeof(head)&&send_all(fd,head,(size_t)n)&&
      (!length||send_all(fd,body,length));
}
static bool field_name(const char *s){
    if(!*s)return false;
    for(;*s;s++){unsigned char ch=(unsigned char)*s;
        if(!((ch>='A'&&ch<='Z')||(ch>='a'&&ch<='z')||(ch>='0'&&ch<='9')||
             strchr("!#$%&'*+-.^_`|~",ch)))return false;
    }return true;
}
static char *trim(char *s){
    while(*s==' '||*s=='\t')++s;
    size_t n=strlen(s);
    while(n&&(s[n-1U]==' '||s[n-1U]=='\t'))s[--n]=0;
    return s;
}
static bool raw_path(const char *target){
    if(strncmp(target,"/fetch",6U)||(target[6]!='?'&&target[6]!=0))return false;
    for(;*target;target++)if((unsigned char)*target<=32U||
      (unsigned char)*target>=127U||*target=='#'||*target=='\\')return false;
    return true;
}
static bool content_size(const char *s,size_t *out){
    size_t n=0;if(!*s)return false;
    for(;*s;s++){
        if(*s<'0'||*s>'9')return false;
        if(n>BODY_CAP)continue; /* saturate without overflow */
        n=n*10U+(size_t)(*s-'0');
    }*out=n;return true;
}
static bool serve(int fd,const char *expected){
    char header[HEAD_CAP+1U];size_t used=0;
    int64_t start=now_ms();if(start<0)return false;
    while(used<HEAD_CAP){
        ssize_t got=receive(fd,header+used,1U,start+10000);
        if(got!=1)return false;
        unsigned char ch=(unsigned char)header[used++];
        if(ch==0||(ch<32U&&ch!='\r'&&ch!='\n'&&ch!='\t')||ch==127U)return false;
        if(used>=4U&&!memcmp(header+used-4U,"\r\n\r\n",4U))break;
    }
    if(used<4U||memcmp(header+used-4U,"\r\n\r\n",4U))return false;
    header[used]=0;
    /* Only CRLF lines, no lone CR/LF, obs-fold or alternate request syntax. */
    for(size_t i=0;i<used;i++){
        if((header[i]=='\r'&&(i+1U>=used||header[i+1U]!='\n'))||
           (header[i]=='\n'&&(i==0U||header[i-1U]!='\r')))return false;
    }
    char *line=strstr(header,"\r\n");*line=0;
    char *target=strchr(header,' ');if(!target)return false;*target++=0;
    char *version=strchr(target,' ');if(!version)return false;*version++=0;
    if(strcmp(version,"HTTP/1.1"))return false;
    if(!raw_path(target))return reply(fd,404U,NULL);
    if(strcmp(header,"POST"))return reply(fd,405U,NULL);
    char *token=NULL,*cl=NULL;unsigned tokens=0,cls=0;bool unsupported=false;
    for(char *p=line+2;*p;){
        char *end=strstr(p,"\r\n");if(!end)return false;
        if(p==end)break;
        *end=0;
        char *colon=strchr(p,':');if(!colon)return false;*colon=0;
        if(!field_name(p))return false;
        char *value=trim(colon+1);
        if(!strcasecmp(p,"x-videoroll-internal-token")){token=value;++tokens;}
        else if(!strcasecmp(p,"content-length")){cl=value;++cls;}
        else if(!strcasecmp(p,"transfer-encoding")||!strcasecmp(p,"expect"))unsupported=true;
        p=end+2;
    }
    /* Rust obtains the token before body extraction. Duplicate token is
     * an explicit conservative rejection, not Rust HeaderMap first value. */
    if(!tokens)return reply(fd,401U,"internal service credentials required");
    if(tokens!=1U||strlen(token)!=strlen(expected)||
      !vr_crypto_constant_time_equal((const unsigned char*)token,
         (const unsigned char*)expected,strlen(expected)))
        return reply(fd,403U,"invalid internal service credentials");
    /* Fixed body only, no ambiguous framing or pipelined dispatch. */
    size_t n=0;
    if(unsupported||cls!=1U||!content_size(cl,&n))return reply(fd,400U,"unsupported egress request framing");
    if(n>BODY_CAP)return reply(fd,413U,"egress request body is too large");
    char *body=malloc(n?n:1U);if(!body)return reply(fd,502U,"egress fetch failed");
    start=now_ms();if(start<0){free(body);return false;}
    size_t pos=0;vr_egress_fetch_error result={413U,"egress request body is too large"};
    while(pos<n){
        ssize_t got=receive(fd,body+pos,n-pos,start+10000);
        if(got==-2){result=(vr_egress_fetch_error){408U,"egress request body deadline exceeded"};break;}
        if(got<=0)break;
        pos+=(size_t)got;
    }
    if(pos==n)result=vr_egress_fetch_validate_only(body,n);
    vr_crypto_clear(body,n);free(body);
    return reply(fd,result.status,result.detail);
}
int main(int argc,char **argv){
    if(argc!=2||!argv[1][0])return 2;
    char *end=NULL;errno=0;long num=strtol(argv[1],&end,10);
    if(errno||*end||num<3||num>INT_MAX||!owned_fd((int)num))return 2;
    int fd=(int)num;vr_config config;vr_error error;char expected[68]={0};
    /* This executable never opens a configured bind. Require no bind knob
     * so a production launcher cannot accidentally select it as a listener. */
    if(getenv("VIDEOROLL_V2_EGRESS_BIND")||getenv("VIDEOROLL_V2_HTTP_SOCKET")||
       getenv("VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND")||
       !vr_config_load_egress(&config,&error)||
       !vr_auth_internal_service_token(&config,expected,sizeof(expected),&error))return 2;
    bool ok=serve(fd,expected);vr_crypto_clear(expected,sizeof(expected));
    (void)shutdown(fd,SHUT_WR);close(fd);
    return ok?0:1;
}
