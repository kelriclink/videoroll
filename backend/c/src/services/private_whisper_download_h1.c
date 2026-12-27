/* Private, noninstalled literal browser-token immutable Whisper snapshot POST. The
 * framing and monitor primitives are derived from the earlier isolated H1
 * owner, without any model recommendation, SAU, DB or normal LWS caller. */
#define _GNU_SOURCE
#include "private_whisper_download_h1.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/whisper_snapshot_control.h"
#include "model_fs_domain_private.h"
#include "model_snapshot_domain_private.h"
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
#define BC (2U*1024U*1024U)
#define URL_CAP 16384U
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
    frame *f=p->data;
    if(!f->head||!f->auth||f->complete||!f->body||f->body_n>f->body_cap||
       n>f->body_cap-f->body_n||at!=f->body+f->body_n)return -1;
    f->body_n+=n;return 0;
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
typedef struct {span token,type;size_t length;bool cookie;} selected;
static int qualify(frame *f,selected *out){
    if(!wire(f))return 400;
    unsigned host=0,cl=0,xt=0,auth=0,ct=0,conn=0;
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
        }else if(iequal(f,h.key,"cookie"))out->cookie=true;
        else if(iequal(f,h.key,"content-type")){
            if(++ct!=1U)return 400;
            out->type=h.semantic;
        }
    }
    if(host!=1U||cl!=1U||llhttp_message_needs_eof(&f->parser))return 400;
    if(out->length>BC)return 413;
    if(f->parser.content_length!=out->length)return 400;
    out->token=xt?x:a; /* exact presence precedence including empty x */
    return 0;
}
static bool token_valid(const frame *f,span s,const char *token){
    if(!token)return false;
    size_t n=strnlen(token,TC+1U);
    if(n<32U||n>TC||s.n>TC)return false;
    if(s.n>=7U&&!memcmp(f->raw+s.off,"Bearer ",7U)){s.off+=7U;s.n-=7U;}
    return s.n==n&&vr_crypto_constant_time_equal((const unsigned char *)f->raw+s.off,(const unsigned char *)token,n);
}
static int read_body(frame *f,int fd,const atomic_bool *stop,int64_t deadline,size_t length){
    f->body=malloc(length?length:1U);
    if(!f->body)return 500;
    f->body_cap=length;
    llhttp_resume(&f->parser);
    if(!length){
        llhttp_errno_t rc=llhttp_execute(&f->parser,f->body,0U);
        return rc==HPE_PAUSED&&f->complete?0:501; /* no inferred completion */
    }
    while(f->body_n<length&&ready(fd,POLLIN,stop,deadline)){
        size_t start=f->body_n,cap=length-start;
        if(cap>16384U)cap=16384U;
        ssize_t n=recv(fd,f->body+start,cap,MSG_DONTWAIT);
        if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        if(n<=0)return -1;
        llhttp_errno_t rc=llhttp_execute(&f->parser,f->body+start,(size_t)n);
        if(f->body_n!=start+(size_t)n)return 400;
        if(rc==HPE_PAUSED)return f->complete&&f->body_n==length&&
            llhttp_get_error_pos(&f->parser)==f->body+f->body_n?0:400;
        if(rc!=HPE_OK)return 400;
    }
    return -1;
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
      case 501:reason="Not Implemented";payload="{\"detail\":\"Whisper snapshot outside qualified subset\"}";break;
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
#define SNAPSHOT_OPERATION_MS INT64_C(900000)
#define SNAPSHOT_ROOT_MAX VR_MODEL_DOMAIN_ROOT_MAX
/* Same-TU startup owner. Retention is opaque and process-lifetime only:
 * domain, exact snapshot disposition, settings pool/lane, no borrowed frame,
 * plan/cancel/config, no caller authority constructor or replay API. */
struct vr_private_whisper_download_retained {
    int listener,uncertain_listener_fd,uncertain_accepted_fd;
    vr_model_fs_domain *domain;
    vr_snapshot_settings_owner *settings;
    bool retire,retain;
    const atomic_bool *stop;
    char *token,*root,*database_url;
    vr_snapshot_staging_result snapshot;
};
typedef struct vr_private_whisper_download_retained whisper_download_owner;
static bool immutable_whisper(const vr_whisper_snapshot_plan *plan){
    const vr_snapshot_request_result *t=vr_whisper_snapshot_tuple(plan);
    if(!plan||!t||!t->ready||vr_snapshot_plan_is_embedding(plan)||strlen(t->revision)!=40U)return false;
    for(size_t i=0;i<40U;++i){
        unsigned char c=(unsigned char)t->revision[i];
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return true;
}
static bool printable_root(const char *s){
    if(!s)return false;
    for(const unsigned char *p=(const unsigned char *)s;*p;++p)
        if(*p<32U||*p>=127U)return false; /* Rust lossy path conversion held */
    return true;
}
static bool snapshot_reply(const whisper_download_owner *owner,const vr_whisper_snapshot_plan *plan,
        char **answer){
    const vr_snapshot_request_result *t=vr_whisper_snapshot_tuple(plan);
    if(!t||!t->ready||!owner->snapshot.promoted||owner->snapshot.status!=200U||*answer)return false;
    const char *root=NULL;
    if(vr_model_fs_domain_whisper_root(owner->domain,&root)!=VR_MODEL_FS_OK||!root||
       strcmp(root,owner->root))return false;
    size_t a=strlen(root),b=strlen(t->name),written=0;
    if(!a||a>SNAPSHOT_ROOT_MAX||!b||b>64U||a>SIZE_MAX-b-2U)return false;
    char *path=malloc(a+b+2U);
    if(!path)return false;
    memcpy(path,root,a);path[a]='/';memcpy(path+a+1U,t->name,b+1U);
    vr_json_document *doc=NULL;
    vr_error ignored;vr_error_clear(&ignored);
    bool ok=vr_json_parse("{}",2U,4096U,&doc,&ignored)&&
        vr_json_object_set_string(doc,"name",t->name,b,&ignored)&&
        vr_json_object_set_string(doc,"path",path,a+1U+b,&ignored)&&
        vr_json_object_set_u64(doc,"size_bytes",owner->snapshot.size,&ignored)&&
        vr_json_write(doc,answer,&written,&ignored)&&*answer&&written<=BC;
    vr_json_document_free(doc);vr_crypto_clear(path,a+b+2U);free(path);
    vr_crypto_clear(&ignored,sizeof(ignored));
    return ok;
}
/* Only fixed original-compatible error cases are projected; arbitrary
 * settings, URLs, provider text or filesystem error is never rendered. */
static int snapshot_failure(const vr_snapshot_staging_result *r,const char **json){
    const char *detail=r->detail?r->detail:"";
    if(r->status==503U&&!strcmp(detail,"model already exists; set force=true to overwrite"))
        return 502; /* original Rust AppError::Unavailable */
    if(r->status==400U&&!strcmp(detail,"invalid Hugging Face repository or file path")){
        *json="{\"detail\":\"invalid input: invalid Hugging Face repository or file path\"}";return 400;
    }
    if(r->status==413U){
        if(!strcmp(detail,"model snapshot exceeds 512 GiB"))
            *json="{\"detail\":\"payload too large: model snapshot exceeds 512 GiB\"}";
        else if(!strcmp(detail,"model snapshot size overflow"))
            *json="{\"detail\":\"payload too large: model snapshot size overflow\"}";
        else if(!strcmp(detail,"Hugging Face model has too many files"))
            *json="{\"detail\":\"payload too large: Hugging Face model has too many files\"}";
        else return 503;
        return 413;
    }
    return r->status==500U?500:r->status==502U?502:503;
}
static int whisper_download_operation(whisper_download_owner *owner,frame *f,int fd,
        const vr_whisper_snapshot_plan *plan,int64_t deadline,char **answer,const char **json){
    if(!owner->domain||!owner->settings||owner->retire||
       !f->auth||!f->complete||!f->used||f->operation_used||!immutable_whisper(plan)||
       !live(owner->stop,deadline)||!peer_idle(fd))return -1;
    if(vr_model_fs_domain_verify(owner->domain)!=VR_MODEL_FS_OK){owner->retain=true;return -1;}
    f->operation_used=true;owner->retire=true;
    peer_watch w={.fd=fd,.stop=owner->stop,.deadline=deadline};
    atomic_init(&w.canceled,false);atomic_init(&w.done,false);atomic_init(&w.exited,false);
    pthread_t thread;
    if(pthread_create(&thread,NULL,watch_peer,&w))return 501;
    bool attempted=false,ok=false;
    if(live(owner->stop,deadline)&&peer_idle(fd)&&!atomic_load(&w.canceled)){
        attempted=true;
        /* Actual independent immutable anonymous HF snapshot domain API.
         * The core provides all live transport/config/root/journal evidence;
         * no generic URI, FS, provider-credential or caller proof supplied. */
        ok=vr_snapshot_operator_execute_whisper_domain(owner->domain,plan,owner->settings,
            deadline,&w.canceled,&owner->snapshot);
    }
    bool joined=finish_watch(thread,&w);
    if(!joined||owner->snapshot.ownership_uncertain||owner->snapshot.retained_tx||
       vr_model_fs_domain_verify(owner->domain)!=VR_MODEL_FS_OK)owner->retain=true;
    bool current=joined&&!atomic_load(&w.canceled)&&live(owner->stop,deadline)&&peer_idle(fd);
    if(!attempted||!current||owner->retain){
        if(owner->snapshot.promoted)owner->retain=true;
        return -1;
    }
    if(ok&&owner->snapshot.status==200U&&owner->snapshot.promoted){
        if(!snapshot_reply(owner,plan,answer)){owner->retain=true;return -1;}
        *json=*answer;return 200;
    }
    /* A promotion without fully acknowledged release/typed result or
     * inconsistent success state is retained, never represented as retryable. */
    if(ok||owner->snapshot.promoted||owner->snapshot.status==200U){
        owner->retain=true;return -1;
    }
    return snapshot_failure(&owner->snapshot,json);
}
/* Same actual raw parser and typed immutable plan admission is used in
 * the no-effect socketpair fixture. No domain is created by the fixture. */
static int prepare_download_frame(frame *f,int fd,const char *token,const atomic_bool *stop,
    int64_t deadline,vr_whisper_snapshot_plan **plan,char **detail,const char **json,const char **plain){
    selected req={0};int status=qualify(f,&req);
    if(!status&&req.cookie)status=501;
    if(!status&&!token_valid(f,req.token,token))status=401;
    if(!status&&(!exact(f,f->method,"POST")||!exact(f,f->target,"/api/v1/subtitle/models/download"))){
        status=404;*json="{\"detail\":\"subtitle browser operation not found\"}";
    }
    if(!status&&!req.type.n){status=415;*plain="Expected request with `Content-Type: application/json`";}
    if(!status&&!iequal(f,req.type,"application/json"))status=501;
    if(!status){f->auth=true;status=read_body(f,fd,stop,deadline,req.length);}
    if(!status&&(!live(stop,deadline)||!peer_idle(fd)))status=-1;
    if(status)return status;
    if(!f->complete||f->used)return 500;
    f->used=true;unsigned typed_status=0;bool preflight_plain=false;
    if(!vr_whisper_snapshot_begin_typed(f->body,f->body_n,stop,
            plan,&typed_status,detail,&preflight_plain)){
        if(typed_status==400U||typed_status==409U||typed_status==413U||typed_status==422U||
           typed_status==500U||typed_status==501U||typed_status==502U||typed_status==503U){
            status=(int)typed_status;
            if(*detail&&strnlen(*detail,BC+1U)<=BC){
                if(preflight_plain&&(status==400||status==422||status==413))*plain=*detail;
                else if(!preflight_plain)*json=*detail;
            }
        }else status=500;
    }else if(!live(stop,deadline)||!peer_idle(fd))status=-1;
    else if(!immutable_whisper(*plan))status=501;
    return status;
}
static int serve_whisper_download(whisper_download_owner *owner,int fd,vr_error *error){
    frame *f=calloc(1,sizeof(*f));
    vr_whisper_snapshot_plan *plan=NULL;
    char *detail=NULL,*answer=NULL;
    const char *json=NULL,*plain=NULL;
    int result=-1,status=-1;
    int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t deadline=now+15000;
    init(f);
    status=read_head(f,fd,owner->stop,now+6000);
    if(!status)status=prepare_download_frame(f,fd,owner->token,owner->stop,deadline,&plan,&detail,&json,&plain);
    if(!status){
        /* Actual operation has one absolute 15-minute cap, including the
         * bounded immutable manifest and all streams, never per-file reset. */
        int64_t operation_start=clock_ms();
        if(operation_start<0||operation_start>INT64_MAX-SNAPSHOT_OPERATION_MS)status=-1;
        else{
            deadline=operation_start+SNAPSHOT_OPERATION_MS;
            status=whisper_download_operation(owner,f,fd,plan,deadline,&answer,&json);
        }
    }
    if(status==501&&!json)json="{\"detail\":\"Whisper snapshot outside qualified subset\"}";
    if(status>0&&live(owner->stop,deadline))result=respond(fd,status,plain,json,owner->stop,deadline);
done:
    /* Preserve even an acknowledged promotion if its HTTP disposition was
     * lost; do not imply that a retry is harmless. Core detaches retained
     * transaction from plan, DB/lane/cancel and borrowed frame. */
    if(owner->snapshot.promoted&&result!=200)owner->retain=true;
    if(plan)vr_whisper_snapshot_free(plan);
    if(detail){vr_crypto_clear(detail,strlen(detail));free(detail);}
    if(answer){vr_crypto_clear(answer,strlen(answer));free(answer);}
    if(f){if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);}
    if(close(fd)){owner->uncertain_accepted_fd=fd;owner->retain=true;result=-1;}
    if(result<0)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper snapshot stopped or receipt uncertain");
    return result;
}
int vr_private_whisper_download_h1_run(int listener,int *supervisor_socket,const vr_config *config,
        const atomic_bool *stop,vr_private_whisper_download_retained **retained,vr_error *error){
    /* Allocate private holder before adopting FD. Retained output must be
     * empty. Actual domain receive owns supervisor socket only on its rule. */
    if(!error||!supervisor_socket||*supervisor_socket<0||*supervisor_socket==listener||
       !retained||*retained)return -1;
    whisper_download_owner *owner=calloc(1,sizeof(*owner));
    if(!owner)return -1;
    owner->listener=listener;owner->uncertain_listener_fd=owner->uncertain_accepted_fd=-1;owner->stop=stop;
    int result=-1;
    struct sockaddr_storage addr={0};
    vr_error_clear(error);
    if(!config||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
    const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR");
    owner->root=startup_copy(root?root:"/models/whisper",1U,SNAPSHOT_ROOT_MAX);
    owner->token=startup_copy(config->internal_token,32U,TC);
    owner->database_url=startup_copy(config->database_url,1U,URL_CAP);
    if(!owner->token||!owner->root||!printable_root(owner->root)||!owner->database_url){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"owned Whisper snapshot startup not qualified");goto done;
    }
    int64_t now=clock_ms();
    if(now<0||atomic_load(stop))goto done;
    vr_model_fs_result entered=vr_model_fs_domain_receive(supervisor_socket,VR_MODEL_DOMAIN_WHISPER,
        owner->root,now+15000,stop,&owner->domain);
    if(entered!=VR_MODEL_FS_OK||!owner->domain){
        if(owner->domain)owner->retain=true;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper snapshot supervisor domain not qualified");goto done;
    }
    /* Dedicated settings session is opened once from trusted startup
     * configuration. No request can select a connection or SQL. */
    if(atomic_load(stop)||(owner->settings=vr_snapshot_settings_open(owner->database_url,error))==NULL)goto done;
    while(!atomic_load(stop)&&!owner->retire){
        if(vr_model_fs_domain_verify(owner->domain)!=VR_MODEL_FS_OK){owner->retain=true;goto done;}
        if(!ready(owner->listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper snapshot listener stopped");goto done;
        }
        int fd,got=take_loopback(owner->listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve_whisper_download(owner,fd,error)<0)goto done;
    }
    result=0;
done:
    if(listener>=0&&close(listener)){
        owner->uncertain_listener_fd=listener;owner->retain=true;result=-1;
    }
    owner->listener=-1;
    if(owner->snapshot.ownership_uncertain||owner->snapshot.retained_tx)owner->retain=true;
    if(!owner->retain&&owner->domain&&vr_model_fs_domain_close(&owner->domain)!=VR_MODEL_FS_OK)
        owner->retain=true;
    if(!owner->retain&&owner->settings){vr_snapshot_settings_close(owner->settings);owner->settings=NULL;}
    clear_copy(owner->token);clear_copy(owner->root);clear_copy(owner->database_url);
    owner->token=owner->root=owner->database_url=NULL;owner->stop=NULL;
    if(owner->retain){
        if(owner->domain)vr_model_fs_domain_retain_uncertain(owner->domain);
        *retained=owner;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned Whisper snapshot retained; operator recovery required");
        return -1;
    }
    vr_crypto_clear(owner,sizeof(*owner));free(owner);
    return result;
}

#ifdef VR_PRIVATE_WHISPER_DOWNLOAD_FRAME_FIXTURE
int vr_private_whisper_download_frame_fixture(const char *request,size_t length,const char *token,char name[65]){
    if(!request||!length||length>8192U||!token||!name)return -1;
    name[0]=0;
    frame *f=calloc(1,sizeof(*f));vr_whisper_snapshot_plan *plan=NULL;
    char *detail=NULL;const char *json=NULL,*plain=NULL;
    int fd[2]={-1,-1};int status=-1;
    atomic_bool stop=ATOMIC_VAR_INIT(false);int64_t now=clock_ms();
    if(!f||now<0||socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0,fd))goto done;
    if(send(fd[0],request,length,MSG_NOSIGNAL)!=(ssize_t)length)goto done;
    init(f);status=read_head(f,fd[1],&stop,now+1000);
    if(!status)status=prepare_download_frame(f,fd[1],token,&stop,now+1000,&plan,&detail,&json,&plain);
    if(!status){
        const vr_snapshot_request_result *t=vr_whisper_snapshot_tuple(plan);
        if(!t||strlen(t->name)>64U)status=-1;
        else memcpy(name,t->name,strlen(t->name)+1U);
    }
done:
    if(fd[0]>=0)(void)close(fd[0]);if(fd[1]>=0)(void)close(fd[1]);
    if(plan)vr_whisper_snapshot_free(plan);
    if(detail){vr_crypto_clear(detail,strlen(detail));free(detail);}
    if(f){if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);}
    return status;
}
#endif
