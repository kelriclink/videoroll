#define _GNU_SOURCE
#include "sau_h1_import.h"
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
#include "sau_delete_proxy_private.h"
#endif
#include "videoroll/auth.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/sau_config_policy.h"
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
typedef struct {span type,service_token;size_t length;bool cookie;} selected;
static int qualify(frame *f,selected *out){
    if(!wire(f))return 400;
    unsigned host=0,cl=0,ct=0,conn=0,service=0;
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
    unsigned auth=0,cookie=0;span fallback={0};
#endif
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
        }
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
        else if(iequal(f,h.key,"authorization")){
            if(++auth!=1U)return 400;
            fallback=h.semantic;
        }else if(iequal(f,h.key,"cookie")){
            if(++cookie!=1U)return 400;
            out->cookie=true;
        }else if(iequal(f,h.key,"x-videoroll-v2-internal-token")){
#else
        else if(iequal(f,h.key,"x-videoroll-internal-token")){
#endif
            if(++service!=1U)return 400;
            out->service_token=h.semantic;
        }
        else if(iequal(f,h.key,"content-type")){
            if(++ct!=1U)return 400;
            out->type=h.semantic;
        }
    }
    #ifdef VR_PRIVATE_SAU_IMPORT_PROXY
    if(!service)out->service_token=fallback;
#endif
    if(host!=1U||cl!=1U||llhttp_message_needs_eof(&f->parser))return 400;
    if(out->length>BC)return 413;
    if(f->parser.content_length!=out->length)return 400;
    return 0;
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
      case 501:reason="Not Implemented";payload="{\"detail\":\"SAU import not qualified\"}";break;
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
/* SAU is a distinct private standalone role: never receives Bilibili owner,
 * v2/Bearer token, callback or normalized request. Only literal raw paths. */
#ifndef VR_PRIVATE_SAU_IMPORT_PROXY
typedef struct {
    int listener;
    vr_sau_owned_db *db;
    bool enabled;
    char token[68],*database_url;
    const atomic_bool *stop;
    bool retire;
} sau_owner;
static const char *sau_platform(const frame *f){
    if(!exact(f,f->method,"POST"))return NULL;
    if(exact(f,f->target,"/accounts/douyin"))return "douyin";
    if(exact(f,f->target,"/accounts/xiaohongshu"))return "xiaohongshu";
    if(exact(f,f->target,"/accounts/kuaishou"))return "kuaishou";
    return NULL;
}
#endif
typedef struct {
    const char *name,*file,*detail;
    size_t name_n,file_n;
    const atomic_bool *cancel,*stop;
    int64_t deadline;
} sau_fields;
static int sau_field(void *opaque,const char *name,const char *filename,bool filename_present,
        const char *bytes,size_t n){
    sau_fields *f=opaque;
    (void)filename;(void)filename_present; /* Rust uses field name/bytes only */
    if(!live(f->stop,f->deadline)||atomic_load(f->cancel))return 503;
    if(!strcmp(name,"account_name")&&!f->name){
        if(n>4096U)return 501; /* unusually long whitespace may be valid */
        /* multer Field::text() performs BOM sniffing before name() trims.
         * Do not treat a potentially decoded valid account as raw invalid. */
        if((n>=3U&&!memcmp(bytes,"\xef\xbb\xbf",3U))||
           (n>=2U&&(!memcmp(bytes,"\xff\xfe",2U)||!memcmp(bytes,"\xfe\xff",2U))))return 501;
        char normalized[65];
        bool valid=vr_sau_account_name(bytes,n,normalized);
        vr_crypto_clear(normalized,sizeof(normalized));
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
        if(!valid)return 501; /* gateway accepts broader Unicode names; hold */
#else
        if(!valid){f->detail="{\"detail\":\"invalid input: invalid account name\"}";return 400;}
#endif
        f->name=bytes;f->name_n=n;
    }else if(!strcmp(name,"file")&&!f->file){
        if(n>1024U*1024U){
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
            f->detail="{\"detail\":\"invalid input: SAU storage_state exceeds 1 MiB\"}";
#else
            f->detail="{\"detail\":\"invalid input: storage_state exceeds 1 MiB\"}";
#endif
            return 400;}
        char *secret=NULL;size_t length=0;const char *invalid=NULL;
        vr_sau_canonical_result cr=vr_sau_import_secret_checked((const unsigned char *)bytes,n,&secret,&length,&invalid);
        if(secret){vr_crypto_clear(secret,length+1U);free(secret);}
        if(cr!=VR_SAU_CANONICAL_OK){
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
            return 501; /* native storage-state canonical subset only */
#else
            if(cr==VR_SAU_CANONICAL_REJECTED&&invalid){
                if(!strcmp(invalid,"storage_state must be valid UTF-8 JSON"))f->detail="{\"detail\":\"invalid input: storage_state must be valid UTF-8 JSON\"}";
                else if(!strcmp(invalid,"storage_state root must be an object"))f->detail="{\"detail\":\"invalid input: storage_state root must be an object\"}";
                else if(!strcmp(invalid,"storage_state must contain a cookies array"))f->detail="{\"detail\":\"invalid input: storage_state must contain a cookies array\"}";
                else if(!strcmp(invalid,"storage_state origins must be an array"))f->detail="{\"detail\":\"invalid input: storage_state origins must be an array\"}";
                else return 501;
                return 400;
            }
            return 501;
#endif
        }
        f->file=bytes;f->file_n=n;
    }else{
#ifdef VR_PRIVATE_SAU_IMPORT_PROXY
        f->detail="{\"detail\":\"invalid input: unexpected SAU multipart field\"}";
#else
        f->detail="{\"detail\":\"invalid input: unexpected or duplicate multipart field\"}";
#endif
        return 400;}
    return live(f->stop,f->deadline)&&!atomic_load(f->cancel)?200:503;
}
/* Same parser and accepted-frame lifetime, separate typed operation owner.
 * No reuse after attempting mutation. No raw secret/DB error reaches response. */
#ifndef VR_PRIVATE_SAU_IMPORT_PROXY
static int sau_operation(sau_owner *owner,frame *f,int fd,const char *platform,
        const char *boundary,int64_t deadline,char **answer,const char **json){
    if(!owner->db||owner->retire||!f->auth||!f->complete||f->used||
       !live(owner->stop,deadline)||!peer_idle(fd))return -1;
    f->used=true;
    peer_watch w={.fd=fd,.stop=owner->stop,.deadline=deadline};
    atomic_init(&w.canceled,false);atomic_init(&w.done,false);atomic_init(&w.exited,false);
    pthread_t thread;
    if(pthread_create(&thread,NULL,watch_peer,&w))return 501;
    sau_fields fields={.cancel=&w.canceled,.stop=owner->stop,.deadline=deadline};
    int status=vr_multipart_visit_fields_strict(boundary,f->body,f->body_n,BC,&w.canceled,sau_field,&fields);
    if(status==200&&!fields.name){status=400;fields.detail="{\"detail\":\"invalid input: account_name is required\"}";}
    if(status==200&&!fields.file){status=400;fields.detail="{\"detail\":\"invalid input: file is required\"}";}
    if(status==400&&fields.detail)*json=fields.detail;
    else if(status!=200&&status!=503)status=501; /* stricter MIME/grammar held */
    if(status==200&&live(owner->stop,deadline)&&peer_idle(fd)&&!atomic_load(&w.canceled)){
        f->operation_used=true;owner->retire=true;
        char p[65],*secret=NULL;size_t secret_n=0;
        vr_error ignored={0};
        vr_sau_db_outcome outcome=VR_SAU_DB_HELD;
        /* Reuse the exact qualified canonical subset and same typed validation;
         * never bind borrowed raw file directly. */
        if(vr_sau_account_name(fields.name,fields.name_n,p)&&
           vr_sau_import_secret_checked((const unsigned char *)fields.file,fields.file_n,&secret,&secret_n,NULL)==VR_SAU_CANONICAL_OK&&
           live(owner->stop,deadline)&&!atomic_load(&w.canceled))
            outcome=vr_sau_db_import_owned(owner->db,platform,p,secret,deadline,&w.canceled,owner->stop,answer,&ignored);
        if(secret){vr_crypto_clear(secret,secret_n+1U);free(secret);}
        vr_crypto_clear(p,sizeof(p));vr_crypto_clear(&ignored,sizeof(ignored));
        if(outcome==VR_SAU_DB_COMMIT_UNKNOWN||outcome==VR_SAU_DB_COMMITTED_HELD)status=-1;
        else if(outcome==VR_SAU_DB_COMMITTED&&*answer&&(*answer)[0]&&strnlen(*answer,BC+1U)<=BC){status=200;*json=*answer;}
        else if(outcome==VR_SAU_DB_BUSY_LOGIN_ACK){status=409;*json="{\"detail\":\"conflict: account is busy; wait for browser login\"}";}
        else if(outcome==VR_SAU_DB_BUSY_JOB_ACK){status=409;*json="{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";}
        else{status=503;*json="{\"detail\":\"bounded SAU import held\"}";}

    }else if(status==200)status=-1;
    vr_crypto_clear(&fields,sizeof(fields));
    if(!finish_watch(thread,&w))return -1;
    return atomic_load(&w.canceled)||!live(owner->stop,deadline)||!peer_idle(fd)?-1:status;
}
static int serve_sau(sau_owner *owner,int fd,vr_error *error){
    frame *f=calloc(1,sizeof(*f));
    char *answer=NULL,boundary[71]={0};
    int result=-1,status=-1;
    const char *json=NULL;
    int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t deadline=now+15000;
    init(f);
    status=read_head(f,fd,owner->stop,now+6000);
    selected req={0};
    if(!status)status=qualify(f,&req);
    if(!status&&!req.service_token.n){status=401;json="{\"detail\":\"internal service credentials required\"}";}
    if(!status&&(req.service_token.n!=67U||!vr_crypto_constant_time_equal(
       (const unsigned char *)f->raw+req.service_token.off,(const unsigned char *)owner->token,67U))){
        status=403;json="{\"detail\":\"invalid internal service credentials\"}";
    }
    const char *platform=NULL;
    if(!status){platform=sau_platform(f);if(!platform)status=404;}
    if(!status&&!vr_multipart_boundary_strict(f->raw+req.type.off,req.type.n,boundary))status=501;
    if(!status&&(!owner->enabled)){
        status=409;json="{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}";
    }
    if(!status){f->auth=true;status=read_body(f,fd,owner->stop,deadline,req.length);}
    if(!status&&(!live(owner->stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status)status=sau_operation(owner,f,fd,platform,boundary,deadline,&answer,&json);
    if(status==501&&!json)json="{\"detail\":\"SAU import outside qualified subset\"}";
    if(status>0&&live(owner->stop,deadline))result=respond(fd,status,NULL,json,owner->stop,deadline);
done:
    if(answer){vr_crypto_clear(answer,strlen(answer));free(answer);}
    vr_crypto_clear(boundary,sizeof(boundary));
    if(f){if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);}
    if(close(fd))result=-1;
    if(result<0)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned SAU import stopped or delivery uncertain");
    return result;
}
/* The existing C internal-service secret helper uses ASCII trim. Hold
 * non-ASCII source secret rather than miscompare Rust Unicode trim/case. */
static bool sau_token(const vr_config *cfg,char token[68],vr_error *error){
    if(!cfg->legacy_internal_secret)return false;
    size_t n=strnlen(cfg->legacy_internal_secret,512U);
    if(!n||n>=512U)return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)cfg->legacy_internal_secret[i];
        if(c<32U||c>=127U)return false;
    }
    return vr_auth_internal_service_token(cfg,token,68U,error)&&strlen(token)==67U;
}
int vr_h1_owned_sau_import_run(int listener,const vr_config *config,bool allow_import,const char *fixture_root,const char *fixture_marker,const atomic_bool *stop,vr_error *error){
    int result=-1;
    sau_owner owner={.listener=listener,.stop=stop};
    struct sockaddr_storage addr={0};
    if(!error)goto done;
    vr_error_clear(error);
    if(!config||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
    if(!sau_token(config,owner.token,error)||(owner.database_url=startup_copy(config->database_url,1U,URL_CAP))==NULL){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"owned SAU startup config not qualified");goto done;}
    owner.enabled=config->sau_external_checker&&allow_import;
    if(allow_import&&!config->sau_external_checker){vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"SAU import requires the external checker");goto done;}
    if(owner.enabled){
        if(atomic_load(stop)||(owner.db=vr_sau_owned_db_open(owner.database_url,fixture_root,fixture_marker,error))==NULL)goto done;
    }
    while(!atomic_load(stop)&&!owner.retire){
        if(!ready(owner.listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned SAU listener stopped");goto done;
        }
        int fd,got=take_loopback(owner.listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve_sau(&owner,fd,error)<0)goto done;
    }
    result=0;
done:
    if(listener>=0&&close(listener))result=-1;
    if(!vr_sau_owned_db_close(owner.db))result=-1;
    clear_copy(owner.database_url);
    vr_crypto_clear(&owner,sizeof(owner));
    return result;
}

#else
/* Distinct orchestrator owner. No standalone DB symbol is linked here. */
static const char *proxy_platform(const frame *f){
    if(!exact(f,f->method,"POST"))return NULL;
    if(exact(f,f->target,"/api/v1/settings/publish/social/accounts/douyin"))return "douyin";
    if(exact(f,f->target,"/api/v1/settings/publish/social/accounts/xiaohongshu"))return "xiaohongshu";
    if(exact(f,f->target,"/api/v1/settings/publish/social/accounts/kuaishou"))return "kuaishou";
    return NULL;
}
static bool proxy_auth(const frame *f,span token,const char *expected){
    size_t n=strlen(expected);
    if(token.n>=7U&&!memcmp(f->raw+token.off,"Bearer ",7U)){token.off+=7U;token.n-=7U;}
    return token.n==n&&vr_crypto_constant_time_equal((const unsigned char*)f->raw+token.off,(const unsigned char*)expected,n);
}
static int serve_import_proxy(int fd,const vr_config *cfg,const atomic_bool *stop,bool *attempted){
    frame *f=calloc(1,sizeof(*f));
    char *answer=NULL,boundary[71]={0},name[65]={0};const char *json=NULL;
    int result=-1,status=-1;int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t deadline=now+40000;
    init(f);status=read_head(f,fd,stop,now+6000);
    selected req={0};if(!status)status=qualify(f,&req);
    if(!status&&req.cookie)status=501;
    if(!status&&!proxy_auth(f,req.service_token,cfg->internal_token))status=401;
    const char *platform=NULL;
    if(!status){platform=proxy_platform(f);if(!platform)status=404;}
    if(!status&&!vr_multipart_boundary_strict(f->raw+req.type.off,req.type.n,boundary))status=501;
    if(!status){f->auth=true;status=read_body(f,fd,stop,deadline,req.length);}
    if(!status&&(!live(stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status){
        peer_watch w={.fd=fd,.stop=stop,.deadline=deadline};
        atomic_init(&w.canceled,false);atomic_init(&w.done,false);atomic_init(&w.exited,false);
        pthread_t thread;if(pthread_create(&thread,NULL,watch_peer,&w))status=503;
        else{
            sau_fields fields={.cancel=&w.canceled,.stop=stop,.deadline=deadline};
            status=vr_multipart_visit_fields_strict(boundary,f->body,f->body_n,BC,&w.canceled,sau_field,&fields);
            if(status==200&&!fields.name){status=400;fields.detail="{\"detail\":\"invalid input: SAU account_name missing\"}";}
            if(status==200&&!fields.file){status=400;fields.detail="{\"detail\":\"invalid input: SAU storage_state file missing\"}";}
            if(status==400&&fields.detail)json=fields.detail;
            else if(status!=200&&status!=503)status=501;
            if(status==200){
                if(!vr_sau_account_name(fields.name,fields.name_n,name))status=501;
                else if(!live(stop,deadline)||!peer_idle(fd)||atomic_load(&w.canceled))status=-1;
                else{
                    *attempted=true;
                    status=(int)vr_sau_import_proxy_call(cfg,platform,name,fields.file,fields.file_n,
                        deadline,&w.canceled,&answer,&json);
                }
            }
            vr_crypto_clear(&fields,sizeof(fields));
            if(!finish_watch(thread,&w)||atomic_load(&w.canceled)||!live(stop,deadline)||!peer_idle(fd))status=-1;
        }
    }
    if(status>0&&live(stop,deadline))result=respond(fd,status,NULL,json,stop,deadline);
done:
    if(answer){vr_crypto_clear(answer,strlen(answer));free(answer);}
    vr_crypto_clear(boundary,sizeof(boundary));vr_crypto_clear(name,sizeof(name));
    if(f){if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);}
    if(close(fd))result=-1;
    return result;
}
int vr_sau_import_proxy_h1_run(int listener,const vr_config *cfg,const atomic_bool *stop,vr_error *error){
    int result=-1;bool attempted=false;struct sockaddr_storage addr={0};
    char *url=NULL,*secret=NULL,*token=NULL;
    if(!error||!cfg||!stop||atomic_load(stop)||!listener_address(listener,&addr,error))goto done;
    url=startup_copy(cfg->social_publisher_url,1U,256U);
    secret=startup_copy(cfg->legacy_internal_secret,16U,512U);
    token=startup_copy(cfg->internal_token,32U,4096U);
    vr_config frozen={.social_publisher_url=url,.legacy_internal_secret=secret,.internal_token=token};
    uint16_t port=0;
    if(!url||!secret||!token||!vr_sau_delete_proxy_origin(&frozen,&port)||port==ntohs(bound_port(&addr))||
       !vr_config_validate_internal_service(&frozen,error))goto done;
    while(!atomic_load(stop)&&!attempted){
        if(!ready(listener,POLLIN,stop,INT64_MAX)){if(atomic_load(stop))break;goto done;}
        int fd,got=take_loopback(listener,&fd,error);
        if(got<0)goto done;
        if(got==1&&serve_import_proxy(fd,&frozen,stop,&attempted)<0)goto done;
    }
    result=0;
done:
    if(listener>=0&&close(listener))result=-1;
    clear_copy(url);clear_copy(secret);clear_copy(token);
    return result;
}
#endif
