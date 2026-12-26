/* Private, noninstalled literal browser-token Whisper model DELETE. The
 * framing and monitor primitives are derived from the earlier isolated H1
 * owner, without any model recommendation, SAU, DB or normal LWS caller. */
#define _GNU_SOURCE
#include "private_whisper_delete_h1.h"
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
#include "model_snapshot_settings_private.h"
unsigned int vr_subtitle_embedding_delete_domain(vr_model_fs_domain *,const char *root,bool authenticated,
    bool canonical_raw,const char *name,size_t length,int64_t deadline,
    const atomic_bool *,vr_model_delete_retained **,const char **);
#endif
#include "videoroll/crypto.h"
#include <llhttp.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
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
#define TC 4096U
typedef struct {size_t off,n;} span;
typedef struct {span key,val,semantic;bool key_done,val_done;} occurrence;
typedef struct {
    llhttp_t parser;
    llhttp_settings_t settings;
    char raw[HC],*body;
    size_t raw_n,body_n,body_cap,count;
    span method,target;
    occurrence h[NC];
    unsigned begins;
    bool head,auth,complete,used,operation_used;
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
    if(!f->auth||f->complete||f->body_n!=f->body_cap)return -1;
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
typedef struct {span token;size_t length;bool cookie;} selected;
static int qualify(frame *f,selected *out){
    if(!wire(f))return 400;
    unsigned host=0,cl=0,xt=0,auth=0,ct=0,conn=0,cookies=0;
    span x={0},a={0};
    for(size_t i=0;i<f->count;++i){
        occurrence h=f->h[i];
        if(iequal(f,h.key,"host")){
            if(++host!=1U||!h.semantic.n)return 400;
        }else if(iequal(f,h.key,"content-length")){
            if(++cl!=1U||!decimal(f,h.semantic,&out->length))return 400;
        }else if(iequal(f,h.key,"transfer-encoding")||iequal(f,h.key,"expect")||
                 iequal(f,h.key,"upgrade")||iequal(f,h.key,"trailer")||
                 iequal(f,h.key,"forwarded")||iequal(f,h.key,"via")||
                 iprefix(f,h.key,"x-forwarded-")||iprefix(f,h.key,"proxy-")||
                 iequal(f,h.key,"x-original-url")||iequal(f,h.key,"x-rewrite-url"))return 400;
        else if(iequal(f,h.key,"connection")){
            if(++conn!=1U||(!iequal(f,h.semantic,"close")&&!iequal(f,h.semantic,"keep-alive")))return 400;
        }else if(iequal(f,h.key,"x-videoroll-v2-internal-token")){
            if(++xt!=1U)return 400;
            x=h.semantic;
        }else if(iequal(f,h.key,"authorization")){
            if(++auth!=1U)return 400;
            a=h.semantic;
        }else if(iequal(f,h.key,"cookie")){
            if(++cookies!=1U)return 400;
            out->cookie=true;
        }else if(iequal(f,h.key,"content-type")){
            if(++ct!=1U)return 400;
        }
    }
    if(host!=1U||llhttp_message_needs_eof(&f->parser))return 400;
    if(out->length||f->parser.content_length)return 501;
    out->token=xt?x:a; /* original Rust precedence includes an empty token header */
    return 0;
}
static bool token_valid(const frame *f,span s,const char *token){
    if(!token)return false;
    size_t n=strnlen(token,TC+1U);
    if(n<32U||n>TC||s.n>TC)return false;
    if(s.n>=7U&&!memcmp(f->raw+s.off,"Bearer ",7U)){s.off+=7U;s.n-=7U;}
    return s.n==n&&vr_crypto_constant_time_equal((const unsigned char *)f->raw+s.off,(const unsigned char *)token,n);
}
/* Resume the same parser and require a real message_complete callback. */
static int read_body(frame *f){
    f->body=malloc(1U);
    if(!f->body)return 500;
    f->body_cap=0U;
    llhttp_resume(&f->parser);
    llhttp_errno_t rc=llhttp_execute(&f->parser,f->body,0U);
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
      case 501:reason="Not Implemented";payload="{\"detail\":\"Whisper deletion outside qualified subset\"}";break;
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
/* Same fixed error allowlist as B127; unknown SQL/provider messages masked. */
typedef struct {int fd;const atomic_bool *stop;int64_t deadline;atomic_bool canceled,done,exited;} peer_watch;
static void *watch_peer(void *arg){
    peer_watch *w=arg;
    while(!atomic_load(&w->done)){
        if(!live(w->stop,w->deadline)||!peer_idle(w->fd)){
            atomic_store(&w->canceled,true);break;
        }
        struct pollfd p={.fd=w->fd,.events=POLLIN|POLLRDHUP};
        int rc=poll(&p,1,25);
        if(rc<0&&errno==EINTR)continue;
        if(rc<0||(rc>0&&(p.revents&(POLLIN|POLLRDHUP|POLLERR|POLLHUP|POLLNVAL)))){
            atomic_store(&w->canceled,true);break;
        }
    }
    atomic_store(&w->exited,true); /* last access to watch memory */
    return NULL;
}
static bool finish_watch(pthread_t thread,peer_watch *w){
    atomic_store(&w->done,true);
    if(pthread_join(thread,NULL)){
        struct timespec wait={.tv_sec=0,.tv_nsec=1000000};
        while(!atomic_load(&w->exited))(void)nanosleep(&wait,NULL);
        return false;
    }
    return true;
}
/* This plaintext admission target can only carry a configured token over
 * exact loopback. Reject wildcard, other 127/8, mapped IPv6 and ambiguous
 * sockaddr sizes. Check both the bound listener and actual accepted peer. */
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
static char *startup_copy(const char *s,size_t minimum,size_t maximum){
    if(!s)return NULL;
    size_t n=strnlen(s,maximum+1U);
    if(n<minimum||n>maximum)return NULL;
    char *copy=malloc(n+1U);
    if(copy)memcpy(copy,s,n+1U);
    return copy;
}
static void clear_copy(char *s){if(s){vr_crypto_clear(s,strlen(s));free(s);}}
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
/* Private Unix PG fixture only. This is not arbitrary caller-configured
 * DB connectivity: exact fixture directory, fixed database/port, no
 * credentials, service names, TCP hosts or URI escaping. A real supervisor
 * subsequently pins the same fixture's model root. */
static bool embedding_db_root(const char *url,char expected[VR_MODEL_DOMAIN_ROOT_MAX+1U]){
    static const char prefix[]="postgresql:///vr_embedding_delete_fixture?host=/tmp/vr-embedding-delete-fixture-";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *name=url+sizeof(prefix)-1U;
    if(strlen(name)!=sizeof("XXXXXX/pg&port=5432")-1U||strcmp(name+6U,"/pg&port=5432"))return false;
    for(size_t i=0;i<6U;++i)if(!((name[i]>='A'&&name[i]<='Z')||(name[i]>='a'&&name[i]<='z')||
        (name[i]>='0'&&name[i]<='9')))return false;
    int n=snprintf(expected,VR_MODEL_DOMAIN_ROOT_MAX+1U,"/tmp/vr-embedding-delete-fixture-%.6s/models",name);
    return n>0&&(size_t)n<=VR_MODEL_DOMAIN_ROOT_MAX;
}
#endif
typedef struct {
    int listener;
    vr_model_fs_domain *domain;
    vr_model_delete_retained *retained;
    const atomic_bool *stop;
    char *token,*root;
    bool retire,retain_domain;
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    vr_snapshot_settings_owner *settings;
    char generation[65];
#endif
} whisper_delete_owner;
static bool ascii_alnum(unsigned char c){
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
}
/* Rust browser native static /models/download, /models/upload are POST
 * only and take precedence over dynamic DELETE. Never delete those names. */
static int whisper_path(const frame *f,char name[65]){
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    static const char prefix[]="/api/v1/subtitle/embedding/models/";
#else
    static const char prefix[]="/api/v1/subtitle/models/";
#endif
    if(!exact(f,f->method,"DELETE")||f->target.n<=sizeof(prefix)-1U||
       memcmp(f->raw+f->target.off,prefix,sizeof(prefix)-1U))return 404;
    const char *leaf=f->raw+f->target.off+sizeof(prefix)-1U;
    size_t n=f->target.n-(sizeof(prefix)-1U);
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)leaf[i];
        if(c=='%'||c=='?'||c=='#'||c=='\\')return 501;
        if(c=='/')return 404;
    }
    /* The browser decode_path rejects dot segments before the native
     * remove_model validator. Nonliteral encodings remain held above. */
    if((n==1U&&leaf[0]=='.')||(n==2U&&!memcmp(leaf,"..",2U)))return 404;
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    if((n==8U&&!memcmp(leaf,"download",8U))||(n==4U&&!memcmp(leaf,"list",4U)))return 405;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true")))return 409;
#else
    if((n==8U&&!memcmp(leaf,"download",8U))||(n==6U&&!memcmp(leaf,"upload",6U)))return 405;
#endif
    if(n>64U||!ascii_alnum((unsigned char)leaf[0]))return 400;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)leaf[i];
        if(!ascii_alnum(c)&&c!='.'&&c!='_'&&c!='-')return 400;
    }
    memcpy(name,leaf,n);name[n]=0;return 0;
}
static int whisper_405(int fd,const atomic_bool *stop,int64_t deadline){
    static const char payload[]="{\"detail\":\"Method Not Allowed\"}";
    char header[192];
    int n=snprintf(header,sizeof(header),"HTTP/1.1 405 Method Not Allowed\r\nContent-Type: application/json\r\nAllow: POST\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",sizeof(payload)-1U);
    return n>0&&(size_t)n<sizeof(header)&&send_all(fd,header,(size_t)n,stop,deadline)&&
        send_all(fd,payload,sizeof(payload)-1U,stop,deadline)?405:-1;
}
static int whisper_delete_operation(whisper_delete_owner *owner,frame *f,int fd,
        const char *name,int64_t deadline,const char **json){
    if(!owner->domain||owner->retained||owner->retire||!f->auth||!f->complete||
       !f->used||f->operation_used||f->body_n||!live(owner->stop,deadline)||!peer_idle(fd))return -1;
    if(vr_model_fs_domain_verify(owner->domain)!=VR_MODEL_FS_OK){owner->retain_domain=true;return -1;}
    f->operation_used=true;owner->retire=true;
    peer_watch w={.fd=fd,.stop=owner->stop,.deadline=deadline};
    atomic_init(&w.canceled,false);atomic_init(&w.done,false);atomic_init(&w.exited,false);
    pthread_t thread;
    if(pthread_create(&thread,NULL,watch_peer,&w))return 501;
    int status=-1;
    if(live(owner->stop,deadline)&&peer_idle(fd)&&!atomic_load(&w.canceled)){
        const char *wire=NULL;
        /* Auth/canonical booleans are local consequences of the actual
         * accepted frame above, not input arguments or FS ownership. */
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
        unsigned int rc=501U;
        char *selected=NULL,generation[65]={0};bool uncertain=false;
        /* Rust selects translate configuration once for this operation.
         * Compare the actual transaction to the startup generation and
         * exact supervisor root before entering the journal. The isolated
         * supervisor exclusively owns all model users for the operation. */
        if(vr_snapshot_settings_embedding_root(owner->settings,deadline,&w.canceled,&selected,generation,&uncertain)&&
           selected&&!strcmp(selected,owner->root)&&!strcmp(generation,owner->generation)&&
           live(owner->stop,deadline)&&!atomic_load(&w.canceled)){
            rc=vr_subtitle_embedding_delete_domain(owner->domain,selected,f->auth,true,name,
                strlen(name),deadline,&w.canceled,&owner->retained,&wire);
        }
        clear_copy(selected);vr_crypto_clear(generation,sizeof(generation));
        if(uncertain)owner->retire=true;
        if(!wire)wire="{\"detail\":\"embedding settings generation not qualified\"}";
#else
        unsigned int rc=vr_subtitle_model_delete_domain(owner->domain,f->auth,true,name,
            strlen(name),deadline,&w.canceled,&owner->retained,&wire);
#endif
        if(owner->retained||vr_model_fs_domain_verify(owner->domain)!=VR_MODEL_FS_OK)
            owner->retain_domain=true;
        else if(rc==200U&&wire&&!strcmp(wire,"{\"deleted\":true}")){
            status=200;*json=wire; /* only terminal journal ACK */
        }else if(wire&&(rc==400U||rc==404U||rc==409U||rc==500U||rc==501U||rc==503U)){
            status=(int)rc;*json=wire; /* fixed owned delete DTOs, no raw path */
        }
    }
    if(!finish_watch(thread,&w)){owner->retain_domain=true;return -1;}
    return owner->retain_domain||atomic_load(&w.canceled)||!live(owner->stop,deadline)||!peer_idle(fd)?-1:status;
}
/* The production-private listener and the no-effect frame fixture use the
 * exact same admission, not separate synthetic decoder semantics. */
static int prepare_delete_frame(frame *f,const char *token,char name[65],bool *invalid_name){
    selected req={0};
    int status=qualify(f,&req);
    if(!status&&req.cookie)status=501;
    if(!status&&!token_valid(f,req.token,token))status=401;
    if(status)return status;
    status=whisper_path(f,name);
    *invalid_name=status==400;
    if(status)return status;
    f->auth=true;
    return read_body(f);
}
static int serve_whisper_delete(whisper_delete_owner *owner,int fd,vr_error *error){
    frame *f=calloc(1,sizeof(*f));
    char name[65]={0};
    int result=-1,status=-1;
    const char *json=NULL;
    int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t deadline=now+15000;
    init(f);
    status=read_head(f,fd,owner->stop,now+6000);
    bool invalid_name=false;
    if(!status)status=prepare_delete_frame(f,owner->token,name,&invalid_name);
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    if(invalid_name)json="{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}";
    if(status==409)json="{\"detail\":\"conflict: V1 embedding model deletion disabled\"}";
#else
    if(invalid_name)json="{\"detail\":\"invalid input: invalid model name\"}";
#endif
    if(status==404)json="{\"detail\":\"subtitle browser operation not found\"}";
    /* No body extractor in original Rust. The qualified frame must have
     * actually completed before entering the operator. */
    if(!status&&(!live(owner->stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status){
        if(!f->complete||f->used||f->body_n)status=500;
        else{
            f->used=true;
            status=whisper_delete_operation(owner,f,fd,name,deadline,&json);
        }
    }
    if(status==501&&!json)json="{\"detail\":\"Whisper deletion outside qualified subset\"}";
    if(status>0&&live(owner->stop,deadline))
        result=status==405?whisper_405(fd,owner->stop,deadline):respond(fd,status,NULL,json,owner->stop,deadline);
done:
    if(f){if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);}
    vr_crypto_clear(name,sizeof(name));
    if(close(fd))result=-1;
    if(result<0)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper deletion stopped or receipt uncertain");
    return result;
}
int vr_private_whisper_delete_h1_run(int listener,int *supervisor_socket,const vr_config *config,
        const atomic_bool *stop,vr_model_fs_domain **retained_domain,
        vr_model_delete_retained **retained_delete,vr_error *error){
    /* Validate retained destinations before adopting listener, do not lose
     * an inherited supervisor socket or overwrite prior uncertain evidence. */
    if(!error||!supervisor_socket||*supervisor_socket<0||*supervisor_socket==listener||
       !retained_domain||*retained_domain||!retained_delete||*retained_delete)return -1;
    int result=-1;
    whisper_delete_owner owner={.listener=listener,.stop=stop};
    struct sockaddr_storage addr={0};
    vr_error_clear(error);
    if(!config||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    bool settings_uncertain=false;
    char expected[VR_MODEL_DOMAIN_ROOT_MAX+1U]={0};
    int64_t startup_now=clock_ms();
    if(startup_now<0||!embedding_db_root(config->database_url,expected)||
       !(owner.settings=vr_snapshot_settings_embedding_open(config->database_url,expected,error))||
       !vr_snapshot_settings_embedding_root(owner.settings,startup_now+15000,stop,&owner.root,owner.generation,&settings_uncertain)||
       !owner.root||strcmp(owner.root,expected))goto done;
#else
    const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR");
    owner.root=startup_copy(root?root:"/models/whisper",1U,VR_MODEL_DOMAIN_ROOT_MAX);
#endif
    owner.token=startup_copy(config->internal_token,32U,TC);
    if(!owner.token||!owner.root){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"owned Whisper startup config not qualified");goto done;
    }
    int64_t now=clock_ms();
    if(now<0||atomic_load(stop))goto done;
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    const vr_model_domain_kind kind=VR_MODEL_DOMAIN_EMBEDDING;
#else
    const vr_model_domain_kind kind=VR_MODEL_DOMAIN_WHISPER;
#endif
    vr_model_fs_result entered=vr_model_fs_domain_receive(supervisor_socket,kind,
        owner.root,now+15000,stop,&owner.domain);
    if(entered!=VR_MODEL_FS_OK||!owner.domain){
        if(owner.domain)owner.retain_domain=true;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper supervisor domain not qualified");goto done;
    }
    while(!atomic_load(stop)&&!owner.retire){
        if(vr_model_fs_domain_verify(owner.domain)!=VR_MODEL_FS_OK){
            owner.retain_domain=true;goto done;
        }
        if(!ready(owner.listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper listener stopped");goto done;
        }
        int fd,got=take_loopback(owner.listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve_whisper_delete(&owner,fd,error)<0)goto done;
    }
    result=0;
done:
    if(listener>=0&&close(listener))result=-1;
    /* No active monitor/operator now. Never release a poisoned domain or
     * exact retained deletion evidence; transfer only to empty supervisor
     * destinations validated at entry. No automatic replay/cleanup. */
    if(owner.retained)owner.retain_domain=true;
    if(owner.domain&&!owner.retain_domain&&vr_model_fs_domain_close(&owner.domain)!=VR_MODEL_FS_OK)
        owner.retain_domain=true;
    if(owner.retain_domain||owner.retained){
        *retained_domain=owner.domain;*retained_delete=owner.retained;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper domain retained for uncertain operation");
        result=-1;
    }
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
    vr_snapshot_settings_close(owner.settings);
#endif
    clear_copy(owner.token);clear_copy(owner.root);
    vr_crypto_clear(&owner,sizeof(owner));
    return result;
}

#ifdef VR_PRIVATE_WHISPER_DELETE_FRAME_FIXTURE
/* Parser-only fixture; no domain, listener or file authority is constructed.
 * A private socketpair supplies exact bytes to the actual header receiver. */
int vr_private_whisper_delete_frame_fixture(const char *wire,size_t len,const char *token,char name[65]){
    if(!wire||!len||len>4096U||!token||!name)return -1;
    name[0]=0;
    frame *f=calloc(1,sizeof(*f));
    int fd[2]={-1,-1};int status=-1;
    atomic_bool stop=ATOMIC_VAR_INIT(false);
    int64_t now=clock_ms();
    if(!f||now<0||socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0,fd))goto done;
    if(send(fd[0],wire,len,MSG_NOSIGNAL)!=(ssize_t)len)goto done;
    init(f);
    status=read_head(f,fd[1],&stop,now+1000);
    bool invalid_name=false;
    if(!status)status=prepare_delete_frame(f,token,name,&invalid_name);
    if(!status&&(!f->auth||!f->complete||f->body_n||!peer_idle(fd[1])))status=400;
    if(status)name[0]=0;
done:
    if(fd[0]>=0)(void)close(fd[0]);
    if(fd[1]>=0)(void)close(fd[1]);
    if(f){if(f->body){vr_crypto_clear(f->body,1U);free(f->body);}vr_crypto_clear(f,sizeof(*f));free(f);}
    return status;
}
#endif
