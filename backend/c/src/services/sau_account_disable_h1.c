/* Private raw SAU DELETE first hop. Standalone SQL fixture is the default
 * TU role; the optional orchestrator proxy compiles it out. Shared parser
 * derives from the preceding reviewed H1 capture, never LWS-normalized routing. */
#define _GNU_SOURCE
#include "sau_account_disable_h1.h"
#ifdef VR_PRIVATE_SAU_DELETE_PROXY
#include "sau_delete_proxy_private.h"
#include <pthread.h>
#endif
#include "sau_account_disable_sql.h"
#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include <libpq-fe.h>
#include <llhttp.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#define HC 65536U
#define FC 8192U
#define NC 64U
#define URL_CAP 16384U
typedef struct {size_t off,n;} span;
typedef struct {span key,val,semantic;bool key_done,val_done;} occurrence;
typedef struct {
    llhttp_t parser;
    llhttp_settings_t settings;
    char raw[HC];
    size_t raw_n,count;
    span method,target;
    occurrence h[NC];
    unsigned begins;
    bool head,auth,complete;
} frame;
/* Parser spans must be contiguous locations in the exact immutable receive
 * buffer. No callback supplies a normalized URI or reconstructs a header. */
static bool append(frame *f,span *s,const char *at,size_t n,size_t cap){
    if(!n)return true;
    uintptr_t a=(uintptr_t)at,b=(uintptr_t)f->raw;
    if(a<b||a-b>f->raw_n||n>f->raw_n-(size_t)(a-b)||
       s->n>cap||n>cap-s->n)return false;
    size_t off=(size_t)(a-b);
    if(!s->n)s->off=off;
    else if(off!=s->off+s->n)return false;
    s->n+=n;return true;
}
static int begin(llhttp_t *p){frame *f=p->data;return ++f->begins==1U?0:-1;}
static int method(llhttp_t *p,const char *at,size_t n){frame *f=p->data;return !f->head&&append(f,&f->method,at,n,16U)?0:-1;}
static int target(llhttp_t *p,const char *at,size_t n){frame *f=p->data;return !f->head&&append(f,&f->target,at,n,FC)?0:-1;}
static int field(llhttp_t *p,const char *at,size_t n){
    frame *f=p->data;
    return !f->head&&f->count<NC&&!f->h[f->count].key_done&&append(f,&f->h[f->count].key,at,n,FC)?0:-1;
}
static int field_done(llhttp_t *p){
    frame *f=p->data;
    if(f->head||f->count>=NC||f->h[f->count].key_done||!f->h[f->count].key.n)return -1;
    f->h[f->count].key_done=true;return 0;
}
static int value(llhttp_t *p,const char *at,size_t n){
    frame *f=p->data;
    return !f->head&&f->count<NC&&f->h[f->count].key_done&&!f->h[f->count].val_done&&
        append(f,&f->h[f->count].val,at,n,FC)?0:-1;
}
static int value_done(llhttp_t *p){
    frame *f=p->data;
    if(f->head||f->count>=NC||!f->h[f->count].key_done||f->h[f->count].val_done)return -1;
    f->h[f->count++].val_done=true;return 0;
}
static int headers_done(llhttp_t *p){
    frame *f=p->data;
    if(f->head||f->begins!=1U)return -1;
    f->head=true;return HPE_PAUSED;
}
static int body(llhttp_t *p,const char *at,size_t n){
    (void)p;(void)at;(void)n;return -1;
}
static int complete(llhttp_t *p){
    frame *f=p->data;
    if(!f->auth||f->complete)return -1;
    f->complete=true;return HPE_PAUSED;
}
static void init(frame *f){
    llhttp_settings_init(&f->settings);
    f->settings.on_message_begin=begin;
    f->settings.on_method=method;f->settings.on_url=target;
    f->settings.on_header_field=field;f->settings.on_header_field_complete=field_done;
    f->settings.on_header_value=value;f->settings.on_header_value_complete=value_done;
    f->settings.on_headers_complete=headers_done;f->settings.on_body=body;
    f->settings.on_message_complete=complete;
    llhttp_init(&f->parser,HTTP_REQUEST,&f->settings);
    f->parser.data=f; /* no lenient modes */
}
static int64_t clock_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-16)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool live(const atomic_bool *stop,int64_t deadline){
    int64_t now=clock_ms();return now>=0&&now<deadline&&!atomic_load(stop);
}
static bool ready(int fd,short event,const atomic_bool *stop,int64_t deadline){
    while(live(stop,deadline)){
        struct pollfd p={.fd=fd,.events=event};
        int rc=poll(&p,1,50);
        if(rc<0&&errno==EINTR)continue;
        if(rc<0)return false;
        if(!rc)continue;
        if(p.revents&(POLLERR|POLLHUP|POLLNVAL))return false;
        if(p.revents&event)return live(stop,deadline);
    }
    return false;
}
/* Read at most one byte in header phase: no body consumption even if TCP
 * coalesces headers/body. Deadline absolute, cap fixed, no second request. */
static int read_head(frame *f,int fd,const atomic_bool *stop,int64_t deadline){
    while(f->raw_n<HC&&ready(fd,POLLIN,stop,deadline)){
        char *at=f->raw+f->raw_n;
        ssize_t n=recv(fd,at,1U,MSG_DONTWAIT);
        if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        if(n!=1)return -1;
        unsigned char c=(unsigned char)*at;
        if(c!='\r'&&c!='\n'&&(c<32U||c>=127U))return 400;
        ++f->raw_n;
        llhttp_errno_t rc=llhttp_execute(&f->parser,at,1U);
        if(rc==HPE_PAUSED)return f->head&&llhttp_get_error_pos(&f->parser)==at+1?0:400;
        if(rc!=HPE_OK)return 400;
    }
    return f->raw_n==HC?431:-1;
}
static bool exact(const frame *f,span s,const char *literal){
    return s.n==strlen(literal)&&!memcmp(f->raw+s.off,literal,s.n);
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+32U):c;}
static bool iequal(const frame *f,span s,const char *literal){
    if(s.n!=strlen(literal))return false;
    for(size_t i=0;i<s.n;++i)if(lower((unsigned char)f->raw[s.off+i])!=(unsigned char)literal[i])return false;
    return true;
}
static bool iprefix(const frame *f,span s,const char *literal){
    size_t n=strlen(literal);
    return s.n>=n&&iequal(f,(span){s.off,n},literal);
}
static bool tchar(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c==96U||
        (c&&strchr("!#$%&'*+-.^_|~",(int)c)!=NULL);
}
/* Independently qualify canonical physical spans supplied by llhttp.
 * Parser remains the only framing/HTTP state machine. The checks reject
 * unaccounted wire bytes, folded headers or whitespace before colon. */
static bool wire(frame *f){
    if(!f->method.n||f->method.off||!f->target.n||f->target.off!=f->method.n+1U||
       f->target.off>=f->raw_n||f->raw[f->method.n]!=' ')return false;
    size_t pos=f->target.off+f->target.n;
    static const char suffix[]=" HTTP/1.1\r\n";
    if(pos>f->raw_n||sizeof(suffix)-1U>f->raw_n-pos||memcmp(f->raw+pos,suffix,sizeof(suffix)-1U))return false;
    pos+=sizeof(suffix)-1U;
    if(llhttp_get_http_major(&f->parser)!=1U||llhttp_get_http_minor(&f->parser)!=1U||
       llhttp_get_upgrade(&f->parser))return false;
    for(size_t i=0;i<f->count;++i){
        occurrence *h=&f->h[i];
        if(!h->key_done||!h->val_done||!h->key.n||h->key.off!=pos||
           pos>f->raw_n||h->key.n>=f->raw_n-pos)return false;
        for(size_t j=0;j<h->key.n;++j)if(!tchar((unsigned char)f->raw[pos+j]))return false;
        pos+=h->key.n;
        if(f->raw[pos++]!=':')return false;
        size_t first=pos;
        while(first<f->raw_n&&f->raw[first]==' ')++first;
        size_t last=first;
        while(last<f->raw_n&&f->raw[last]!='\r'){
            unsigned char c=(unsigned char)f->raw[last];
            if(c<32U||c>=127U)return false;
            ++last;
        }
        if(last>=f->raw_n||f->raw_n-last<2U||f->raw[last+1U]!='\n'||last-pos>FC)return false;
        size_t end=last;
        while(end>first&&f->raw[end-1U]==' ')--end;
        if(h->val.n){
            if(h->val.off!=first||(h->val.n!=last-first&&h->val.n!=end-first))return false;
        }else if(end!=first)return false;
        h->semantic=(span){first,end-first}; /* preserve callback span separately */
        pos=last+2U;
    }
    return pos<=f->raw_n&&f->raw_n-pos==2U&&f->raw[pos]=='\r'&&f->raw[pos+1U]=='\n';
}
static bool decimal(const frame *f,span s,size_t *n){
    if(!s.n||s.n>10U)return false;
    size_t q=0;
    for(size_t i=0;i<s.n;++i){
        unsigned char c=(unsigned char)f->raw[s.off+i];
        if(c<'0'||c>'9'||q>(SIZE_MAX-(size_t)(c-'0'))/10U)return false;
        q=q*10U+(size_t)(c-'0');
    }
    *n=q;return true;
}
/* Exact bodyless request only; static path identity is never decoded. */
#ifdef VR_PRIVATE_SAU_DELETE_PROXY
typedef struct {span token;bool cookie;} selected;
static int qualify(frame *f,selected *out){
    if(!wire(f))return 400;
    unsigned host=0,cl=0,conn=0,vt=0,auth=0,cookies=0;
    span v={0},a={0};
    for(size_t i=0;i<f->count;++i){
        occurrence h=f->h[i];
        if(iequal(f,h.key,"host")){
            if(++host!=1U||!h.semantic.n)return 400;
        }else if(iequal(f,h.key,"content-length")){
            size_t length=0;
            if(++cl!=1U||!decimal(f,h.semantic,&length)||length)return 400;
        }else if(iequal(f,h.key,"transfer-encoding")||iequal(f,h.key,"expect")||
                 iequal(f,h.key,"upgrade")||iequal(f,h.key,"trailer")||
                 iequal(f,h.key,"forwarded")||iequal(f,h.key,"via")||
                 iprefix(f,h.key,"x-forwarded-")||iprefix(f,h.key,"proxy-")||
                 iequal(f,h.key,"x-original-url")||iequal(f,h.key,"x-rewrite-url"))return 400;
        else if(iequal(f,h.key,"connection")){
            if(++conn!=1U||(!iequal(f,h.semantic,"close")&&!iequal(f,h.semantic,"keep-alive")))return 400;
        }else if(iequal(f,h.key,"x-videoroll-v2-internal-token")){
            if(++vt!=1U)return 400;
            v=h.semantic;
        }else if(iequal(f,h.key,"authorization")){
            if(++auth!=1U)return 400;
            a=h.semantic;
        }else if(iequal(f,h.key,"cookie")){
            if(++cookies!=1U)return 400;
            out->cookie=true;
        }
    }
    if(host!=1U||llhttp_message_needs_eof(&f->parser)||
       (cl&&f->parser.content_length!=0U))return 400;
    out->token=vt?v:a; /* selected presence, not nonempty fallback */
    return 0;
}
#else
typedef struct {span service_token;} selected;
static int qualify(frame *f,selected *out){
    if(!wire(f))return 400;
    unsigned host=0,cl=0,conn=0,service=0;
    for(size_t i=0;i<f->count;++i){
        occurrence h=f->h[i];
        if(iequal(f,h.key,"host")){
            if(++host!=1U||!h.semantic.n)return 400;
        }else if(iequal(f,h.key,"content-length")){
            size_t length=0;
            if(++cl!=1U||!decimal(f,h.semantic,&length)||length)return 400;
        }else if(iequal(f,h.key,"transfer-encoding")||iequal(f,h.key,"expect")||
                 iequal(f,h.key,"upgrade")||iequal(f,h.key,"trailer")||
                 iequal(f,h.key,"forwarded")||iequal(f,h.key,"via")||
                 iprefix(f,h.key,"x-forwarded-")||iprefix(f,h.key,"proxy-")||
                 iequal(f,h.key,"x-original-url")||iequal(f,h.key,"x-rewrite-url"))return 400;
        else if(iequal(f,h.key,"connection")){
            if(++conn!=1U||(!iequal(f,h.semantic,"close")&&!iequal(f,h.semantic,"keep-alive")))return 400;
        }else if(iequal(f,h.key,"x-videoroll-internal-token")){
            if(++service!=1U)return 400;
            out->service_token=h.semantic;
        }
    }
    if(host!=1U||llhttp_message_needs_eof(&f->parser)||
       (cl&&f->parser.content_length!=0U))return 400;
    return 0;
}
#endif
static int bodyless_complete(frame *f){
    /* No data is read here. Observe parser message completion, not simply
     * inferred CL=0. No allocated body is needed for this role. */
    f->auth=true;
    llhttp_resume(&f->parser);
    llhttp_errno_t rc=llhttp_execute(&f->parser,"",0U);
    return rc==HPE_PAUSED&&f->complete?0:501;
}
/* Reject immediately queued extra bytes/EOF/disconnection; subsequent
 * arrival cannot cause another invocation: the sole socket is closed. */
static bool peer_idle(int fd){
    char byte;
    ssize_t n=recv(fd,&byte,1U,MSG_PEEK|MSG_DONTWAIT);
    return n<0&&(errno==EAGAIN||errno==EWOULDBLOCK);
}
static bool send_all(int fd,const char *s,size_t n,const atomic_bool *stop,int64_t deadline){
    while(n&&ready(fd,POLLOUT,stop,deadline)){
        ssize_t k=send(fd,s,n,MSG_NOSIGNAL|MSG_DONTWAIT);
        if(k<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        if(k<=0)return false;
        s+=k;n-=(size_t)k;
    }
    return !n&&live(stop,deadline);
}
static int respond(int fd,int status,const char *plain,const char *json,const atomic_bool *stop,int64_t deadline){
    const char *reason="Internal Server Error",*payload="{\"detail\":\"internal server error\"}";
    switch(status){
      case 200:if(!json)return -1;reason="OK";break;
      case 400:reason="Bad Request";payload="{\"detail\":\"request framing not qualified\"}";break;
      case 401:reason="Unauthorized";payload="{\"detail\":\"not authorized\"}";break;
      case 404:reason="Not Found";payload="{\"detail\":\"not found\"}";break;
      case 403:reason="Forbidden";payload="{\"detail\":\"forbidden\"}";break;
      case 413:reason="Payload Too Large";payload="{\"detail\":\"request too large\"}";break;
      case 415:reason="Unsupported Media Type";payload="{\"detail\":\"expected JSON\"}";break;
      case 422:reason="Unprocessable Content";payload="{\"detail\":\"invalid JSON input\"}";break;
      case 431:reason="Request Header Fields Too Large";payload="{\"detail\":\"headers too large\"}";break;
      case 501:reason="Not Implemented";payload="{\"detail\":\"account disable operation not qualified\"}";break;
      case 409:reason="Conflict";payload="{\"detail\":\"conflict\"}";break;
      case 502:reason="Bad Gateway";payload="{\"detail\":\"upstream temporarily unavailable\"}";break;
      case 503:reason="Service Unavailable";payload="{\"detail\":\"service temporarily unavailable\"}";break;
      case 500:break;
      default:return -1;
    }
    if(json)payload=json;
    if(plain)payload=plain;
    char head[256];
    size_t n=strlen(payload);
    int k=snprintf(head,sizeof(head),"HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status,reason,plain?"text/plain; charset=utf-8":"application/json",n);
    return k>0&&(size_t)k<sizeof(head)&&send_all(fd,head,(size_t)k,stop,deadline)&&
        send_all(fd,payload,n,stop,deadline)?status:-1;
}
static bool exact_loopback(const struct sockaddr_storage *addr,socklen_t len){
    if(addr->ss_family==AF_INET&&len==sizeof(struct sockaddr_in)){
        struct sockaddr_in in;
        memcpy(&in,addr,sizeof(in));
        return ntohl(in.sin_addr.s_addr)==INADDR_LOOPBACK&&in.sin_port!=0;
    }
    if(addr->ss_family==AF_INET6&&len==sizeof(struct sockaddr_in6)){
        struct sockaddr_in6 in6;
        memcpy(&in6,addr,sizeof(in6));
        return IN6_IS_ADDR_LOOPBACK(&in6.sin6_addr)&&in6.sin6_port!=0&&in6.sin6_scope_id==0U;
    }
    return false;
}
static bool listener_address(int listener,struct sockaddr_storage *addr,vr_error *error){
    int accepted=0,type=0,protocol=0,flags=fcntl(listener,F_GETFL);
    socklen_t n=sizeof(accepted),len=sizeof(*addr);
    if(listener<0||flags<0||!(flags&O_NONBLOCK)||getsockopt(listener,SOL_SOCKET,SO_ACCEPTCONN,&accepted,&n)||
       n!=sizeof(accepted)||!accepted||(n=sizeof(type),getsockopt(listener,SOL_SOCKET,SO_TYPE,&type,&n))||
       n!=sizeof(type)||type!=SOCK_STREAM||
       (n=sizeof(protocol),getsockopt(listener,SOL_SOCKET,SO_PROTOCOL,&protocol,&n))||
       n!=sizeof(protocol)||protocol!=IPPROTO_TCP||getsockname(listener,(struct sockaddr *)addr,&len)||
       !exact_loopback(addr,len)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"exclusive nonblocking exact loopback TCP listener required");
        return false;
    }
    return true;
}
static uint16_t bound_port(const struct sockaddr_storage *addr){
    if(addr->ss_family==AF_INET){struct sockaddr_in in;memcpy(&in,addr,sizeof(in));return in.sin_port;}
    struct sockaddr_in6 in6;memcpy(&in6,addr,sizeof(in6));return in6.sin6_port;
}
static int take_loopback(int listener,int *accepted_fd,vr_error *error){
    *accepted_fd=-1;
    struct sockaddr_storage addr={0};
    if(!listener_address(listener,&addr,error))return -1;
    int fd=accept4(listener,NULL,NULL,SOCK_CLOEXEC|SOCK_NONBLOCK);
    if(fd<0){
        if(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK)return 0;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"accept failed");return -1;
    }
    struct sockaddr_storage peer={0},local={0};
    socklen_t peer_n=sizeof(peer),local_n=sizeof(local);
    if(getpeername(fd,(struct sockaddr *)&peer,&peer_n)||
       getsockname(fd,(struct sockaddr *)&local,&local_n)||
       peer.ss_family!=addr.ss_family||local.ss_family!=addr.ss_family||
       !exact_loopback(&peer,peer_n)||!exact_loopback(&local,local_n)||bound_port(&local)!=bound_port(&addr)){
        (void)close(fd);
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"accepted connection is not exact loopback");
        return -1;
    }
    *accepted_fd=fd;return 1;
}
static bool canonical_uuid(const char *raw,size_t len,char id[37]){
    if(len!=36U)return false;
    for(size_t i=0;i<36U;i++){
        unsigned char c=(unsigned char)raw[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!c||!strchr("0123456789abcdef",(int)c))return false;
    }
    memcpy(id,raw,36U);id[36]='\0';return true;
}
#ifndef VR_PRIVATE_SAU_DELETE_PROXY
/* The only current owner is a noninstalled synthetic fixture. Qualify the
 * actual pathname and immutable root/directory/socket identities before
 * libpq setup and keep their descriptors until the dedicated session closes.
 * The marker check belongs to the mutation transaction, not a prior pool. */
extern char **environ;
typedef struct {
    int root_fd,pg_fd;
    const char *root;
    char marker[33],pg_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    struct stat root_stat,pg_stat,socket_stat;
} fixture;
static bool same_inode(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
       a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool fixture_current(const fixture *f){
    struct stat a,b,c,d,e;
    return f->root_fd>=0&&f->pg_fd>=0&&!lstat(f->root,&a)&&!fstat(f->root_fd,&b)&&
       !fstatat(f->root_fd,"pg",&c,AT_SYMLINK_NOFOLLOW)&&!fstat(f->pg_fd,&d)&&
       !fstatat(f->pg_fd,".s.PGSQL.5432",&e,AT_SYMLINK_NOFOLLOW)&&
       same_inode(&a,&f->root_stat)&&same_inode(&b,&f->root_stat)&&
       same_inode(&c,&f->pg_stat)&&same_inode(&d,&f->pg_stat)&&
       same_inode(&e,&f->socket_stat);
}
static bool lowercase_hex32(const char *p){
    if(!p)return false;
    for(size_t i=0;i<32U;i++)if(!p[i]||!strchr("0123456789abcdef",p[i]))return false;
    return true;
}
static bool fixture_net(void){
    struct ifaddrs *head=NULL;
    if(getifaddrs(&head))return false;
    bool ok=head!=NULL;
    for(struct ifaddrs *i=head;i;i=i->ifa_next)
        if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(head);return ok;
}
static bool fixture_url(const char *url,const char *root){
    static const char prefix[]="postgresql://postgres:",suffix[]="@localhost/postgres?host=";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!lowercase_hex32(p)||strncmp(p+32,suffix,sizeof(suffix)-1U))return false;
    p+=32+sizeof(suffix)-1U;
    char path[256];size_t n=0;
    for(size_t i=0;root[i];i++){
        if(root[i]=='/'){if(n+3U>=sizeof(path))return false;memcpy(path+n,"%2F",3);n+=3U;}
        else{if(n+1U>=sizeof(path))return false;path[n++]=root[i];}
    }
    if(n+6U>=sizeof(path))return false;
    memcpy(path+n,"%2Fpg",6U);return !strcmp(p,path);
}
static bool fixture_open(fixture *f,const char *root,const char *marker,const char *url){
    static const char prefix[]="/tmp/vr-sau-intake-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U)||!marker||strlen(marker)!=32U||
       !lowercase_hex32(marker))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    for(char **e=environ;e&&*e;e++)if(!strncmp(*e,"PG",2))return false;
    if(!fixture_url(url,root)||!fixture_net())return false;
    f->root=root;memcpy(f->marker,marker,33U);
    int k=snprintf(f->pg_path,sizeof(f->pg_path),"%s/pg",root);
    int l=snprintf(f->socket_path,sizeof(f->socket_path),"%s/pg/.s.PGSQL.5432",root);
    if(k<0||(size_t)k>=sizeof(f->pg_path)||l<0||(size_t)l>=sizeof(f->socket_path))return false;
    f->root_fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(f->root_fd<0||fstat(f->root_fd,&f->root_stat)||!S_ISDIR(f->root_stat.st_mode)||
       f->root_stat.st_uid!=geteuid()||(f->root_stat.st_mode&077U))return false;
    f->pg_fd=openat(f->root_fd,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    return f->pg_fd>=0&&!fstat(f->pg_fd,&f->pg_stat)&&S_ISDIR(f->pg_stat.st_mode)&&
       !fstatat(f->pg_fd,".s.PGSQL.5432",&f->socket_stat,AT_SYMLINK_NOFOLLOW)&&
       S_ISSOCK(f->socket_stat.st_mode)&&fixture_current(f);
}
static bool fixture_connection(const fixture *f,PGconn *db){
    struct sockaddr_un addr={0};
    socklen_t len=sizeof(addr);
    int fd=PQsocket(db);
    if(!fixture_current(f)||fd<0||!PQhost(db)||strcmp(PQhost(db),f->pg_path)||
       !PQport(db)||strcmp(PQport(db),"5432")||!PQdb(db)||strcmp(PQdb(db),"postgres")||
       !PQuser(db)||strcmp(PQuser(db),"postgres")||getpeername(fd,(struct sockaddr *)&addr,&len)||
       addr.sun_family!=AF_UNIX||len<=offsetof(struct sockaddr_un,sun_path)||len>sizeof(addr))return false;
    size_t n=(size_t)len-offsetof(struct sockaddr_un,sun_path);
    /* Linux can report the bound server-side name across the fixture's
     * single bind mount rather than the client's path. Both are fixed
     * spellings of the pinned synthetic socket; the marker is still
     * validated in this connected session before any account SQL. */
    return memchr(addr.sun_path,0,n)&&(!strcmp(addr.sun_path,f->socket_path)||
       !strcmp(addr.sun_path,"/var/run/postgresql/.s.PGSQL.5432"));
}
/* A fixed transaction, matching the Rust disable_account -> account_busy
 * lock/order/soft-disable contract. No credential is selected or echoed.
 * Each PG call is polled against the original request deadline and socket.
 * Any protocol ambiguity destroys the dedicated connection, not a retry. */
typedef struct {
    PGconn *db;
    const fixture *owner;
    int peer;
    const atomic_bool *stop;
    int64_t deadline;
} operation;
static bool op_live(operation *o){
    return live(o->stop,o->deadline)&&peer_idle(o->peer);
}
static bool db_poll(operation *o,short events,short *observed){
    while(op_live(o)){
        int fd=PQsocket(o->db);
        if(fd<0)return false;
        struct pollfd p={.fd=fd,.events=events};
        int n=poll(&p,1,20);
        if(n<0){if(errno==EINTR)continue;return false;}
        if(!n)continue;
        if(p.revents&(POLLERR|POLLHUP|POLLNVAL))return false;
        if(p.revents&events){*observed=p.revents;return op_live(o);}
    }
    return false;
}
static PGresult *db_wire(operation *o,const char *sql,int n,const char *const values[],
                         ExecStatusType expected,const char *tag){
    PGresult *reply=NULL;
    PGconn *c=o->db;
    if(!op_live(o)||PQstatus(c)!=CONNECTION_OK||PQisnonblocking(c)!=1||
       !PQsendQueryParams(c,sql,n,NULL,values,NULL,NULL,0))goto failure;
    for(;;){
        if(!op_live(o))goto failure;
        int pending=PQflush(c);
        if(pending<0)goto failure;
        if(!pending)break;
        short got=0;
        if(!db_poll(o,POLLOUT|POLLIN,&got)||((got&POLLIN)&&!PQconsumeInput(c)))goto failure;
    }
    for(;;){
        if(!op_live(o)||PQstatus(c)!=CONNECTION_OK)goto failure;
        if(PQisBusy(c)){
            short got=0;
            if(!db_poll(o,POLLIN,&got)||!PQconsumeInput(c))goto failure;
            continue;
        }
        PGresult *next=PQgetResult(c);
        if(!next)break;
        if(reply||PQresultStatus(next)!=expected||(tag&&strcmp(PQcmdStatus(next),tag))){
            PQclear(next);goto failure;
        }
        reply=next;
    }
    if(reply&&op_live(o)&&PQstatus(c)==CONNECTION_OK)return reply;
failure:
    if(reply)PQclear(reply);
    return NULL;
}
static bool db_command(operation *o,const char *sql,const char *id,const char *tag){
    PGresult *r=db_wire(o,sql,id?1:0,id?&id:NULL,PGRES_COMMAND_OK,tag);
    if(!r)return false;
    PQclear(r);return true;
}
static bool cell(PGresult *r,int column,const char *s){
    return r&&PQntuples(r)==1&&PQnfields(r)>column&&!PQgetisnull(r,0,column)&&
        (size_t)PQgetlength(r,0,column)==strlen(s)&&!memcmp(PQgetvalue(r,0,column),s,strlen(s));
}
static int db_busy(operation *o,const char *query,int n,const char *const values[]){
    PGresult *r=db_wire(o,query,n,values,PGRES_TUPLES_OK,NULL);
    int b=-1;
    if(r&&PQnfields(r)==1&&PQtransactionStatus(o->db)==PQTRANS_INTRANS)
        b=cell(r,0,"t")?1:cell(r,0,"f")?0:-1;
    if(r)PQclear(r);
    return b;
}
static int disable_account(operation *o,const char *id,const char **body_json){
    PGresult *r=NULL;
    int status=-1;
    if(!fixture_connection(o->owner,o->db)||PQtransactionStatus(o->db)!=PQTRANS_IDLE||
       !db_command(o,"BEGIN ISOLATION LEVEL READ COMMITTED READ WRITE",NULL,"BEGIN")||
       !db_command(o,"SET LOCAL search_path TO pg_catalog, pg_temp",NULL,"SET")||
       !db_command(o,"SET LOCAL statement_timeout='3000ms'",NULL,"SET")||
       PQtransactionStatus(o->db)!=PQTRANS_INTRANS)goto done;
    /* The private marker must exist in this exact session/transaction and
     * remain locked against deletion/change before touching an account. */
    const char *marker=o->owner->marker;
    r=db_wire(o,"SELECT 1::text FROM public.sau_direct_intake_fixture_marker"
              " WHERE marker COLLATE pg_catalog.\"C\"=$1::text COLLATE pg_catalog.\"C\" FOR SHARE",
              1,&marker,PGRES_TUPLES_OK,NULL);
    if(!r||PQnfields(r)!=1||!cell(r,0,"1")||
       PQtransactionStatus(o->db)!=PQTRANS_INTRANS||!fixture_connection(o->owner,o->db))goto done;
    PQclear(r);r=NULL;
    r=db_wire(o,VR_SAU_DISABLE_LOCK_SQL,1,&id,PGRES_TUPLES_OK,NULL);
    if(!r||PQnfields(r)!=2||PQntuples(r)>1||PQtransactionStatus(o->db)!=PQTRANS_INTRANS)goto done;
    if(!PQntuples(r)||(!cell(r,0,"douyin")&&!cell(r,0,"xiaohongshu")&&!cell(r,0,"kuaishou"))){
        status=404;*body_json="{\"detail\":\"resource not found: social account not found\"}";goto rollback;
    }
    if(PQgetisnull(r,0,1))goto done;
    bool checking=cell(r,1,"checking");
    PQclear(r);r=NULL;
    /* Rust account_busy separately reads platform/name after lock, then
     * ensure_not_logging_in uses two typed bound values in the same tx. */
    r=db_wire(o,VR_SAU_DISABLE_NAME_SQL,1,&id,PGRES_TUPLES_OK,NULL);
    if(!r||PQntuples(r)!=1||PQnfields(r)!=2||PQgetisnull(r,0,0)||PQgetisnull(r,0,1)||
       PQgetlength(r,0,0)>12||PQgetlength(r,0,1)>512||PQtransactionStatus(o->db)!=PQTRANS_INTRANS)goto done;
    int busy=db_busy(o,VR_SAU_DISABLE_LOGIN_SQL,2,(const char *const[]){PQgetvalue(r,0,0),PQgetvalue(r,0,1)});
    PQclear(r);r=NULL;
    if(busy<0)goto done;
    if(busy){status=409;*body_json="{\"detail\":\"conflict: account is busy; wait for browser login\"}";goto rollback;}
    busy=db_busy(o,VR_SAU_DISABLE_PUBLISH_SQL,1,&id);
    if(busy<0)goto done;
    if(checking||busy){status=409;*body_json="{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto rollback;}
    if(!fixture_connection(o->owner,o->db)||!db_command(o,VR_SAU_DISABLE_UPDATE_SQL,id,"UPDATE 1")||
       PQtransactionStatus(o->db)!=PQTRANS_INTRANS)goto done;
    /* Once COMMIT may be sent, no rollback or retry even if ACK is lost.
     * Only exact COMMIT tag and idle transaction with live peer can succeed. */
    if(fixture_connection(o->owner,o->db)&&db_command(o,"COMMIT",NULL,"COMMIT")&&
       PQtransactionStatus(o->db)==PQTRANS_IDLE&&op_live(o)){
        status=200;*body_json="{\"ok\":true}";
    }
    goto done;
rollback:
    if(!db_command(o,"ROLLBACK",NULL,"ROLLBACK")||PQtransactionStatus(o->db)!=PQTRANS_IDLE)status=-1;
done:
    if(r)PQclear(r);
    return status;
}
static int serve(int fd,PGconn *db,const fixture *owner,const char *token,
                 const atomic_bool *stop,bool *attempted){
    frame *f=calloc(1,sizeof(*f));
    int result=-1;
    int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t deadline=now+15000;
    init(f);
    int status=read_head(f,fd,stop,now+6000);
    selected req={0};
    if(!status)status=qualify(f,&req);
    const char *json=NULL;
    static const char prefix[]="/accounts/";
    const char *raw=f->raw+f->target.off;
    const size_t pn=sizeof(prefix)-1U;
    char id[37]={0};
    if(!status&&(!exact(f,f->method,"DELETE")||f->target.n<=pn||
       memcmp(raw,prefix,pn)||memchr(raw+pn,'/',f->target.n-pn)||
       memchr(raw+pn,'?',f->target.n-pn)||memchr(raw+pn,'#',f->target.n-pn)))
        status=404;
    if(!status&&!req.service_token.n){status=401;json="{\"detail\":\"internal service credentials required\"}";}
    if(!status&&(req.service_token.n!=67U||!vr_crypto_constant_time_equal(
       (const unsigned char *)f->raw+req.service_token.off,(const unsigned char *)token,67U))){
        status=403;json="{\"detail\":\"invalid internal service credentials\"}";
    }
    if(!status&&!canonical_uuid(raw+pn,f->target.n-pn,id))status=400;
    if(!status)status=bodyless_complete(f);
    if(!status&&(!live(stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status){
        *attempted=true; /* at most one business transaction per owner */
        operation o={.db=db,.owner=owner,.peer=fd,.stop=stop,.deadline=deadline};
        status=disable_account(&o,id,&json);
    }
    if(status>0&&live(stop,deadline))result=respond(fd,status,NULL,json,stop,deadline);
done:
    if(f){vr_crypto_clear(f,sizeof(*f));free(f);}
    if(close(fd))result=-1;
    return result;
}
static void quiet_notice(void *opaque,const char *message){(void)opaque;(void)message;}
int vr_sau_account_disable_h1_run(int listener,const vr_config *config,
        const char *fixture_root,const char *fixture_marker,const atomic_bool *stop,vr_error *error){
    PGconn *db=NULL;
    fixture owner={.root_fd=-1,.pg_fd=-1};
    char token[68]={0};
    int result=-1;
    bool attempted=false;
    struct sockaddr_storage addr={0};
    if(!error)goto done;
    vr_error_clear(error);
    if(!config||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
    const char *secret=config->legacy_internal_secret,*url=config->database_url;
    size_t sn=secret?strnlen(secret,512U):0U,un=url?strnlen(url,URL_CAP+1U):0U;
    if(!sn||sn>=512U||!un||un>URL_CAP)goto done;
    /* Qualified ASCII-only secret (original Rust Unicode trim/subcase held). */
    for(size_t i=0;i<sn;i++)if((unsigned char)secret[i]<32U||(unsigned char)secret[i]>=127U)goto done;
    if(!vr_auth_internal_service_token(config,token,sizeof(token),error)||strlen(token)!=67U)goto done;
    /* Only the exact disposable socket URL and private owner root can reach
     * libpq. Blocking setup is outside request lifetime; no SQL at startup. */
    if(!fixture_open(&owner,fixture_root,fixture_marker,url))goto done;
    const char *keys[]={"dbname","connect_timeout","application_name",NULL};
    const char *vals[]={url,"10","videoroll-c-sau-disable-private",NULL};
    db=PQconnectdbParams(keys,vals,1);
    if(!db||PQstatus(db)!=CONNECTION_OK||!fixture_connection(&owner,db)||PQsetnonblocking(db,1)!=0||
       PQtransactionStatus(db)!=PQTRANS_IDLE||PQisBusy(db)||
       !PQparameterStatus(db,"client_encoding")||strcmp(PQparameterStatus(db,"client_encoding"),"UTF8")||
       !PQparameterStatus(db,"server_encoding")||strcmp(PQparameterStatus(db,"server_encoding"),"UTF8"))goto done;
    PQsetNoticeProcessor(db,quiet_notice,NULL);
    while(!atomic_load(stop)&&!attempted){
        if(!ready(listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            goto done;
        }
        int fd,got=take_loopback(listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve(fd,db,&owner,token,stop,&attempted)<0)goto done;
    }
    result=0;
done:
    /* Discard the exact session regardless of DB/response result. A failed
     * RESULT read cannot prove whether COMMIT was received. No replay. */
    if(db)PQfinish(db);
    if(owner.pg_fd>=0&&close(owner.pg_fd))result=-1;
    if(owner.root_fd>=0&&close(owner.root_fd))result=-1;
    vr_crypto_clear(owner.marker,sizeof(owner.marker));
    if(listener>=0&&close(listener))result=-1;
    vr_crypto_clear(token,sizeof(token));
    if(result<0&&error)vr_error_set(error,VR_ERROR_UNAVAILABLE,"private SAU account disable held or delivery uncertain");
    return result;
}
#else
/* Independent orchestrator raw owner: no standalone SQL or credential
 * deletion authority is linked in this target. Only the trusted local SAU
 * sidecar receives the fixed canonical request. */
typedef struct {int fd;int64_t deadline;const atomic_bool *stop;atomic_bool done,cancel,exited;} proxy_watch;
static void *proxy_watch_run(void *opaque){
    proxy_watch *w=opaque;
    while(!atomic_load(&w->done)){
        if(!live(w->stop,w->deadline)||!peer_idle(w->fd)){atomic_store(&w->cancel,true);break;}
        struct pollfd p={.fd=w->fd,.events=POLLIN|POLLRDHUP};
        int r=poll(&p,1,25);
        if(r<0&&errno==EINTR)continue;
        if(r<0||(r>0&&(p.revents&(POLLIN|POLLRDHUP|POLLERR|POLLHUP|POLLNVAL)))){
            atomic_store(&w->cancel,true);break;
        }
    }
    atomic_store(&w->exited,true);return NULL;
}
static bool proxy_watch_stop(pthread_t t,proxy_watch *w){
    atomic_store(&w->done,true);
    if(pthread_join(t,NULL)){
        struct timespec pause={.tv_nsec=1000000L};
        while(!atomic_load(&w->exited))(void)nanosleep(&pause,NULL);
        return false;
    }
    return true;
}
static bool proxy_auth(const frame *f,span token,const char *expected){
    size_t n=strlen(expected);
    if(token.n>=7U&&!memcmp(f->raw+token.off,"Bearer ",7U)){token.off+=7U;token.n-=7U;}
    return token.n==n&&vr_crypto_constant_time_equal((const unsigned char*)f->raw+token.off,(const unsigned char*)expected,n);
}
static int serve_proxy(int fd,const vr_config *cfg,const atomic_bool *stop,bool *attempted){
    static const char prefix[]="/api/v1/settings/publish/social/accounts/";
    frame *f=calloc(1,sizeof(*f));int result=-1,status=-1;
    const char *json=NULL;char id[37]={0};
    int64_t now=clock_ms();if(!f||now<0)goto done;
    int64_t deadline=now+40000;
    init(f);status=read_head(f,fd,stop,now+6000);
    selected req={0};
    if(!status)status=qualify(f,&req);
    if(!status&&req.cookie)status=501; /* no cookie session/database in this owner */
    if(!status&&!proxy_auth(f,req.token,cfg->internal_token))status=401;
    if(!status){
        const char *raw=f->raw+f->target.off;size_t pn=sizeof(prefix)-1U;
        if(!exact(f,f->method,"DELETE")||f->target.n<=pn||memcmp(raw,prefix,pn)||
           memchr(raw+pn,'/',f->target.n-pn)||memchr(raw+pn,'?',f->target.n-pn)||
           memchr(raw+pn,'#',f->target.n-pn)||memchr(raw+pn,'%',f->target.n-pn))status=404;
        else if(!canonical_uuid(raw+pn,f->target.n-pn,id))status=400;
    }
    if(!status)status=bodyless_complete(f);
    if(!status&&(!live(stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status){
        *attempted=true;
        proxy_watch w={.fd=fd,.deadline=deadline,.stop=stop};
        atomic_init(&w.done,false);atomic_init(&w.cancel,false);atomic_init(&w.exited,false);
        pthread_t t;
        if(pthread_create(&t,NULL,proxy_watch_run,&w))status=503;
        else{
            if(!atomic_load(&w.cancel)&&peer_idle(fd)&&live(stop,deadline))
                status=(int)vr_sau_delete_proxy_call(cfg,id,deadline,&w.cancel,&json);
            else status=-1;
            if(!proxy_watch_stop(t,&w)||atomic_load(&w.cancel)||!live(stop,deadline)||!peer_idle(fd))status=-1;
        }
    }
    if(status>0&&live(stop,deadline))result=respond(fd,status,NULL,json,stop,deadline);
done:
    if(f){vr_crypto_clear(f,sizeof(*f));free(f);}vr_crypto_clear(id,sizeof(id));
    if(close(fd))result=-1;
    return result;
}
static char *snapshot(const char *s,size_t min,size_t max){
    if(!s)return NULL;
    size_t n=strnlen(s,max+1U);
    return n>=min&&n<=max?strdup(s):NULL;
}
static void destroy_snapshot(char *s){if(s){vr_crypto_clear(s,strlen(s));free(s);}}
int vr_sau_delete_proxy_h1_run(int listener,const vr_config *cfg,const atomic_bool *stop,vr_error *error){
    int result=-1;bool attempted=false;
    struct sockaddr_storage addr={0};
    char *url=NULL,*secret=NULL,*token=NULL;
    if(!error||!cfg||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
    url=snapshot(cfg->social_publisher_url,1U,256U);
    secret=snapshot(cfg->legacy_internal_secret,16U,512U);
    token=snapshot(cfg->internal_token,32U,4096U);
    vr_config frozen={.social_publisher_url=url,.legacy_internal_secret=secret,.internal_token=token};
    uint16_t port=0;
    if(!url||!secret||!token||!vr_sau_delete_proxy_origin(&frozen,&port)||port==ntohs(bound_port(&addr))||
       !vr_config_validate_internal_service(&frozen,error))goto done;
    while(!atomic_load(stop)&&!attempted){
        if(!ready(listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            goto done;
        }
        int fd,got=take_loopback(listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve_proxy(fd,&frozen,stop,&attempted)<0)goto done;
    }
    result=0;
done:
    if(listener>=0&&close(listener))result=-1;
    destroy_snapshot(url);destroy_snapshot(secret);destroy_snapshot(token);
    if(result<0&&error)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned SAU proxy held or delivery uncertain");
    return result;
}
#endif
