#define _GNU_SOURCE
#include "h1_owned_recommend.h"
#include "videoroll/bilibili_recommend_trusted.h"
#if defined(VR_H1_RECOMMEND_PRIVATE_CORE)
#include "h1_recommend_fixed_core.h"
#endif
#include "videoroll/model_usage.h"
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
#define TC 4096U
#define URL_CAP 16384U
#define ROUTE "/api/v1/bilibili/archive/type/recommend"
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
/* Created only in run() from one immutable startup snapshot. No caller
 * pool/authority argument. Diagnostic accept_once never has a business owner. */
typedef struct {
    int listener;
    vr_db_pool *pool,*usage_pool;
    vr_model_usage_queue *usage;
    char *token,*database_url;
    const atomic_bool *stop;
    bool retire;
} owned_runtime;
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
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-180)return -1;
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
      case 413:reason="Payload Too Large";payload="{\"detail\":\"request too large\"}";break;
      case 415:reason="Unsupported Media Type";payload="{\"detail\":\"expected JSON\"}";break;
      case 422:reason="Unprocessable Content";payload="{\"detail\":\"invalid JSON input\"}";break;
      case 431:reason="Request Header Fields Too Large";payload="{\"detail\":\"headers too large\"}";break;
      case 501:reason="Not Implemented";payload="{\"detail\":\"recommendation operation not qualified\"}";break;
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
static const char *business_detail(int status,const char *e){
    static const struct {int status;const char *message,*json;} known[]={
      {400,"bilibili cookie is not set","{\"detail\":\"invalid input: bilibili cookie is not set\"}"},
      {400,"missing text (and no task summary found)","{\"detail\":\"invalid input: missing text (and no task summary found)\"}"},
      {400,"当前自动处理翻译方式不支持 AI 分区推荐","{\"detail\":\"invalid input: 当前自动处理翻译方式不支持 AI 分区推荐\"}"},
      {400,"Index-Translate must use its own API adapter, not an OpenAI provider","{\"detail\":\"invalid input: Index-Translate must use its own API adapter, not an OpenAI provider\"}"},
      {400,"provider catalog exceeds configured limit","{\"detail\":\"invalid input: provider catalog exceeds configured limit\"}"},
      {400,"unsupported translation provider API type","{\"detail\":\"invalid input: unsupported translation provider API type\"}"},
      {400,"model maximum output must fit into context","{\"detail\":\"invalid input: model maximum output must fit into context\"}"},
      {404,"selected translation provider was removed","{\"detail\":\"resource not found: selected translation provider was removed\"}"},
      {404,"selected translation model was removed","{\"detail\":\"resource not found: selected translation model was removed\"}"}
    };
    for(size_t i=0;i<sizeof(known)/sizeof(known[0]);++i)
        if(status==known[i].status&&!strcmp(e,known[i].message))return known[i].json;
    return NULL;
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
static int owned_operation(owned_runtime *owner,frame *f,int fd,int64_t deadline,
        char **answer,bool *plain,vr_error *error){
    if(!owner||!owner->pool||!owner->stop||!f->auth||!f->complete||!f->used||f->operation_used||owner->retire||
       !live(owner->stop,deadline)||!peer_idle(fd))return -1;
    f->operation_used=true;
    /* Conservative first implementation: retire after one business attempt.
     * Cannot reuse a possibly discarded/uncertain dedicated DB connection. */
    owner->retire=true;
    peer_watch w={.fd=fd,.stop=owner->stop,.deadline=deadline};
    atomic_init(&w.canceled,false);atomic_init(&w.done,false);atomic_init(&w.exited,false);
    pthread_t thread;
    if(pthread_create(&thread,NULL,watch_peer,&w))return 501;
    /* One startup-owned bounded call; only separate explicit fixed-core
     * target selects private transport; default remains hard-held. */
    int status=-1;
    if(live(owner->stop,deadline)&&peer_idle(fd)&&!atomic_load(&w.canceled)){
#if defined(VR_H1_RECOMMEND_PRIVATE_CORE)
        status=vr_h1_recommend_fixed_core(owner->pool,f->body,f->body_n,
            &w.canceled,owner->stop,deadline,owner->usage,answer,plain,error);
#else
        status=vr_bili_recommend_owned_deadline_with_usage(owner->pool,f->body,f->body_n,
            &w.canceled,owner->stop,deadline,owner->usage,answer,plain,error);
#endif
    }
    atomic_store(&w.done,true);
    if(pthread_join(thread,NULL)){
        /* Unexpected error: fail closed, never release stack/socket/owner
         * until the monitor acknowledges its final access. */
        struct timespec wait={.tv_sec=0,.tv_nsec=1000000};
        while(!atomic_load(&w.exited))(void)nanosleep(&wait,NULL);
        return -1;
    }
    return atomic_load(&w.canceled)||!live(owner->stop,deadline)||!peer_idle(fd)?-1:status;
}
static int serve_owned_fd(int fd,const char *token,const atomic_bool *stop,
        owned_runtime *owner,vr_error *error){
    int result=-1,status=-1;
    vr_error e;vr_error_clear(&e);
    char *answer=NULL;
    frame *f=calloc(1,sizeof(*f));
    int64_t now=clock_ms();
    if(!f||now<0)goto done;
    int64_t body_deadline=now+15000;
    int64_t deadline=owner?now+150000:body_deadline;
    init(f);
    status=read_head(f,fd,stop,now+6000);
    selected req={0};
    if(!status)status=qualify(f,&req);
    if(!status&&req.cookie)status=501; /* independent original cookie auth not migrated */
    if(!status&&!token_valid(f,req.token,token))status=401;
    if(!status&&(!exact(f,f->method,"POST")||!exact(f,f->target,ROUTE)))status=404;
    const char *plain=NULL,*json=NULL;
    if(!status&&!req.type.n){status=415;plain="Expected request with \140Content-Type: application/json\140";}
    /* Nonexact media spellings can be valid in Rust; hold rather than claim parity. */
    if(!status&&!iequal(f,req.type,"application/json"))status=501;
    if(!status){f->auth=true;status=read_body(f,fd,stop,body_deadline,req.length);}
    if(!status&&(!live(stop,deadline)||!peer_idle(fd)))status=-1;
    if(!status){
        if(!f->complete||f->used)status=500;
        else{
            f->used=true;
            bool plain_error=false;
            status=vr_bili_recommend_request_preflight(f->body,f->body_n,&plain_error,&e);
            if(status==200){
                if(!owner)status=501; /* standalone pure diagnostic */
                else {
                    plain_error=false;vr_error_clear(&e);
                    status=owned_operation(owner,f,fd,deadline,&answer,&plain_error,&e);
                    if(status==200){
                        if(plain_error||!answer||!answer[0]||strnlen(answer,BC+1U)>BC)status=502;
                        else json=answer;
                    }else if(plain_error){
                        if(status==400)plain="Failed to parse the request body as JSON";
                        else if(status==422)plain="Failed to deserialize the JSON body into the target type";
                        else if(status==413)plain="Failed to buffer the request body";
                    }else if(status==400||status==404)json=business_detail(status,e.message);
                    if(status!=200&&status!=400&&status!=404&&status!=409&&status!=413&&
                       status!=422&&status!=501&&status!=502&&status!=503&&status!=-1)status=500;
                }
            }
            else if(plain_error&&(status==400||status==422||status==413))plain=e.message;
            else if(status!=501)status=500;
        }
    }
    if(status>0&&live(stop,deadline))result=respond(fd,status,plain,json,stop,deadline);
done:
    if(answer){vr_crypto_clear(answer,strlen(answer));free(answer);}
    if(f){
        if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
        vr_crypto_clear(f,sizeof(*f));free(f);
    }
    vr_crypto_clear(&e,sizeof(e));
    /* Linux close on EINTR not retried; FD might already be recycled. */
    if(close(fd))result=-1;
    if(result<0)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned H1 request stopped or delivery uncertain");
    return result;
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
static int accept_owned(int listener,const char *token,const atomic_bool *stop,
        owned_runtime *owner,vr_error *error){
    if(!token||!stop||atomic_load(stop))return -1;
    if(owner&&(owner->listener!=listener||owner->token!=token||owner->stop!=stop||!owner->pool||owner->retire))
        return -1;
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
    return serve_owned_fd(fd,token,stop,owner,error);
}
int vr_h1_owned_recommend_accept_once(int listener,const vr_config *config,
        const atomic_bool *stop,vr_error *error){
    if(!error)return -1;
    vr_error_clear(error);
    return config?accept_owned(listener,config->internal_token,stop,NULL,error):-1;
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
/* Best-effort accounting uses a distinct actual startup-owned pool from
 * the same immutable URL. Never borrow the bounded recommendation read pool,
 * open/reconnect from a request, or turn accounting failure into a request error. */
static void open_usage(owned_runtime *owner){
    if(atomic_load(owner->stop))return;
    vr_error ignored;vr_error_clear(&ignored);
    if(vr_db_pool_open(owner->database_url,1U,1U,&owner->usage_pool,&ignored)){
        if(owner->usage_pool!=owner->pool&&!atomic_load(owner->stop))
            (void)vr_model_usage_queue_create(owner->usage_pool,&owner->usage,&ignored);
        if(!owner->usage){
            if(owner->usage_pool!=owner->pool)vr_db_pool_close(owner->usage_pool);
            owner->usage_pool=NULL;
        }
    }
    vr_crypto_clear(&ignored,sizeof(ignored));
}
/* This synchronous consumer runs only after accepted socket closure, actual
 * core return and monitor completion, outside HTTP/request deadline. At most
 * one captured terminal event, no retry. Legacy usage SQL may block or finish
 * after a later shutdown request; do not detach or free it while active. */
static bool finish_usage(owned_runtime *owner,bool drain){
    if(owner->usage){
        if(drain&&!atomic_load(owner->stop)){
            vr_error ignored;vr_error_clear(&ignored);
            (void)vr_model_usage_queue_drain_one(owner->usage,&ignored);
            vr_crypto_clear(&ignored,sizeof(ignored));
        }
        vr_model_usage_queue_stop(owner->usage);
        if(!vr_model_usage_queue_destroy(&owner->usage)){
            /* Unexpected internal lifetime failure: retain stopped queue
             * and its pool (process-lifetime quarantine), never free a
             * potentially active/uncertain reference or retry a receipt. */
            return false;
        }
    }
    if(owner->usage_pool){vr_db_pool_close(owner->usage_pool);owner->usage_pool=NULL;}
    return true;
}

/* Owns listener exclusively. Blocking pool startup is outside the HTTP
 * request deadline and not qualified for startup cancellation or deployment. */
int vr_h1_owned_recommend_run(int listener,const vr_config *config,
        const atomic_bool *stop,vr_error *error){
    int result=-1;
    owned_runtime owner={.listener=listener,.stop=stop};
    struct sockaddr_storage address={0};
    if(!error)goto done;
    vr_error_clear(error);
    if(!config||!stop||atomic_load(stop)||!listener_address(listener,&address,error))goto done;
    owner.token=startup_copy(config->internal_token,32U,TC);
    owner.database_url=startup_copy(config->database_url,1U,URL_CAP);
    if(!owner.token||!owner.database_url){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"owned recommendation startup snapshot not qualified");goto done;
    }
    if(atomic_load(stop)||!vr_db_pool_open(owner.database_url,1U,1U,&owner.pool,error)||
       !vr_db_pool_single_short_acquire(owner.pool,1U))goto done;
    open_usage(&owner); /* optional startup only; no request has been accepted */
    while(!atomic_load(stop)&&!owner.retire){
        if(!ready(owner.listener,POLLIN,stop,INT64_MAX)){
            if(atomic_load(stop))break;
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned recommendation listener stopped");goto done;
        }
        int status=accept_owned(owner.listener,owner.token,stop,&owner,error);
        if(status<0)goto done; /* never reuse after uncertain frame/lease */
    }
    result=0;
done:
    /* Synchronous operation and monitor ended before cleanup. Future
     * independent bounded DB core must return all leases before closing. */
    if(listener>=0&&close(listener))result=-1;
    if(owner.pool){vr_db_pool_close(owner.pool);owner.pool=NULL;}
    /* Only an actual attempted business frame with locally written response
     * can reach one best-effort post-response drain. A stopped or uncertain
     * response is an explicit drop. The queue contains no fabricated receipt. */
    if(!finish_usage(&owner,result==0&&owner.retire)){
        if(error)vr_error_set(error,VR_ERROR_UNAVAILABLE,"owned recommendation accounting cleanup uncertain");
        result=-1;
    }
    clear_copy(owner.token);clear_copy(owner.database_url);
    vr_crypto_clear(&owner,sizeof(owner));
    return result;
}
