/* Noninstalled fixture-only raw H1 issue/authorize controller. No listener or
 * caller-supplied auth/authority bits; inherited fixture socketpairs only. */
#define _GNU_SOURCE
#include "videoroll/desktop_grants.h"
#include "videoroll/crypto.h"
#include <llhttp.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#define HC 32768U
#define FC 8192U
#define NC 128U
#define ROUTE "/api/v1/desktop/grants"
#define FIXTURE_SECRET "desktop-grant-test-only-secret"
extern char **environ;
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
    bool head,auth,complete,used;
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

/* Literal route first; cookie fields remain in physical wire order, never
 * coalesced. The original issue endpoint consumes no proxy scope headers,
 * and internal service authorization can never substitute for a cookie. */
static int classify(frame *f,vr_desktop_span cookies[NC],size_t *n,size_t *length,bool authorize){
    *n=0;*length=0;
    if(!wire(f))return 400;
    if(authorize){
        if(!exact(f,f->method,"GET")||
           (!exact(f,f->target,"/desktop/authorize")&&!exact(f,f->target,"/api/v1/desktop/authorize")))return 404;
    }else if(!exact(f,f->target,ROUTE)||!exact(f,f->method,"POST"))return 404;
    unsigned host=0,cl=0,conn=0;
    for(size_t i=0;i<f->count;++i){
        occurrence h=f->h[i];
        if(iequal(f,h.key,"host")){
            if(++host!=1U||!exact(f,h.semantic,"localhost"))return 400;
        }else if(iequal(f,h.key,"content-length")){
            if(++cl!=1U||!decimal(f,h.semantic,length))return 400;
        }else if(iequal(f,h.key,"transfer-encoding")||iequal(f,h.key,"expect")||
                 iequal(f,h.key,"upgrade")||iequal(f,h.key,"trailer")||
                 iequal(f,h.key,"forwarded")||iequal(f,h.key,"via")||
                 iequal(f,h.key,"x-original-uri")||iequal(f,h.key,"x-desktop-grant")||
                 iequal(f,h.key,"x-desktop-resource"))return 400;
        else if(iequal(f,h.key,"connection")){
            if(++conn!=1U||(!iequal(f,h.semantic,"close")&&!iequal(f,h.semantic,"keep-alive")))return 400;
        }else if(iequal(f,h.key,"cookie")){
            if(*n>=NC)return 400;
            cookies[(*n)++]=(vr_desktop_span){f->raw+h.semantic.off,h.semantic.n};
        }
    }
    if(host!=1U||(authorize?*length!=0U:cl!=1U)||llhttp_message_needs_eof(&f->parser)||f->parser.content_length!=*length)return 400;
    return 0;
}

static bool owned_peer(int fd,pid_t parent){
    struct sockaddr_un local={0},peer={0};socklen_t a=sizeof(local),b=sizeof(peer);
    struct ucred cred;socklen_t c=sizeof(cred);int kind=0;socklen_t k=sizeof(kind);
    return parent>1&&getppid()==parent&&fd>=3&&
        getsockopt(fd,SOL_SOCKET,SO_TYPE,&kind,&k)==0&&kind==SOCK_STREAM&&
        getsockname(fd,(struct sockaddr*)&local,&a)==0&&local.sun_family==AF_UNIX&&
        getpeername(fd,(struct sockaddr*)&peer,&b)==0&&peer.sun_family==AF_UNIX&&
        a==offsetof(struct sockaddr_un,sun_path)&&b==offsetof(struct sockaddr_un,sun_path)&&
        getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&c)==0&&c==sizeof(cred)&&
        cred.pid==parent&&cred.uid==geteuid()&&cred.gid==getegid();
}
static bool private_net(void){
    struct stat self,init;
    if(stat("/proc/self/ns/net",&self)||stat("/proc/1/ns/net",&init)||
       (self.st_dev==init.st_dev&&self.st_ino==init.st_ino))return false;
    struct ifaddrs *interfaces=NULL;
    if(getifaddrs(&interfaces)!=0)return false;
    bool ok=interfaces!=NULL;
    for(struct ifaddrs *i=interfaces;i;i=i->ifa_next)
        if(!i->ifa_name||strcmp(i->ifa_name,"lo")){ok=false;break;}
    freeifaddrs(interfaces);return ok;
}
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32U;++i)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
/* Startup-only private PG authority. The DSN has no arbitrary parameters,
 * TCP, default socket, service file, or caller SQL. Pin the fixture directory
 * and socket identity before and after open; reject all PG* environment
 * overrides. These are private fixture proofs, not production authority. */
typedef struct {int root,pg;struct stat sock,root_st,pg_st;char path[64],marker[33];} db_owner;
static void owner_close(db_owner *o){if(o->pg>=0)close(o->pg);if(o->root>=0)close(o->root);o->pg=o->root=-1;}
static bool endpoint_current(const db_owner *o){
    struct stat current,root,pg;
    int r=open(o->path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC),d=-1;
    bool ok=r>=0&&fstat(r,&root)==0&&root.st_dev==o->root_st.st_dev&&root.st_ino==o->root_st.st_ino&&
        root.st_uid==geteuid()&&(root.st_mode&0777U)==0700U;
    if(ok)d=openat(r,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    ok=ok&&d>=0&&fstat(d,&pg)==0&&pg.st_dev==o->pg_st.st_dev&&pg.st_ino==o->pg_st.st_ino&&
        fstatat(d,".s.PGSQL.5432",&current,AT_SYMLINK_NOFOLLOW)==0&&S_ISSOCK(current.st_mode)&&
        current.st_dev==o->sock.st_dev&&current.st_ino==o->sock.st_ino;
    if(d>=0)close(d);if(r>=0)close(r);return ok;
}
static bool pinpoint(const char *url,db_owner *o){
    o->root=o->pg=-1;
    for(char **v=environ;v&&*v;++v)if(!strncmp(*v,"PG",2U))return false;
    static const char pre[]="postgresql://postgres:",middle[]="@localhost/postgres?host=%2Ftmp%2Fvr-b93-";
    if(!url||strncmp(url,pre,sizeof(pre)-1U))return false;
    const char *p=url+sizeof(pre)-1U;
    if(!hex32(p)||strncmp(p+32U,middle,sizeof(middle)-1U))return false;
    p+=32U+sizeof(middle)-1U;
    if(strlen(p)!=13U||strcmp(p+8U,"%2Fpg"))return false;
    for(size_t i=0;i<8U;++i)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    char root[64];int n=snprintf(root,sizeof(root),"/tmp/vr-b93-%.*s",8,p);
    if(n<=0||(size_t)n>=sizeof(root))return false;
    o->root=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;
    if(o->root<0||fstat(o->root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&0777U)!=0700U)goto bad;
    o->root_st=st;memcpy(o->path,root,(size_t)n+1U);
    o->pg=openat(o->root,"pg",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(o->pg<0||fstat(o->pg,&o->pg_st)||fstatat(o->pg,".s.PGSQL.5432",&o->sock,AT_SYMLINK_NOFOLLOW)||!S_ISSOCK(o->sock.st_mode))goto bad;
    return true;
bad:owner_close(o);return false;
}
static bool owned_db(const char *url,const char *marker,db_owner *authority,vr_db_pool **db){
    if(!marker||strlen(marker)!=32U||!hex32(marker)||!pinpoint(url,authority))return false;
    /* Constant options imposed by this owner; never use supplied options.
     * Three-second statements and a 250ms lock deadline bound the legacy
     * synchronous libpq calls. An uncertain transport is never retried. */
    char bounded[512];int n=snprintf(bounded,sizeof(bounded),"%s&options=-c%%20statement_timeout%%3D3000%%20-c%%20lock_timeout%%3D250%%20-c%%20search_path%%3Dpg_catalog%%2Cpublic",url);
    vr_error err;vr_db_result *row=NULL;bool ok=n>0&&(size_t)n<sizeof(bounded)&&
        vr_db_pool_open(bounded,1U,1U,db,&err)&&endpoint_current(authority)&&
        vr_db_query_params(*db,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL "
             "AND current_setting('statement_timeout')='3s' AND current_setting('lock_timeout')='250ms' "
             "AND EXISTS(SELECT 1 FROM public.desktop_b93_test_guard WHERE marker=$1)",
             1,(const char *const[]){marker},&row,&err)&&vr_db_result_rows(row)==1U;
    if(ok){memcpy(authority->marker,marker,33U);const char *v=vr_db_result_value(row,0,0,NULL);ok=v&&!strcmp(v,"t");}
    vr_db_result_free(row);vr_crypto_clear(bounded,sizeof(bounded));
    if(!ok&&*db){vr_db_pool_close(*db);*db=NULL;}
    if(!ok)owner_close(authority);
    return ok;
}
typedef struct {int fd,control;pid_t parent;int64_t deadline;atomic_bool stop;const db_owner *db;} permit_context;
static bool permit(void *arg){
    const permit_context *p=arg;
    return live(&p->stop,p->deadline)&&owned_peer(p->fd,p->parent)&&endpoint_current(p->db)&&peer_idle(p->fd)&&
        (p->control<0||owned_peer(p->control,p->parent));
}
static bool respond(permit_context *p,unsigned status,const vr_desktop_grants_reply *reply){
    char body[768]={0},head[256]={0};int n;
    const char *reason=status==200U?"OK":status==204U?"No Content":status==403U?"Forbidden":status==400U?"Bad Request":status==401U?"Unauthorized":
        status==404U?"Not Found":status==413U?"Payload Too Large":status==431U?"Request Header Fields Too Large":
        status==501U?"Not Implemented":status==502U?"Bad Gateway":status==503U?"Service Unavailable":"Internal Server Error";
    if(status==204U)n=0;
    else if(status==200U&&reply&&reply->token[0])n=snprintf(body,sizeof(body),
        "{\"token\":\"%s\",\"desktop_type\":\"%s\",\"resource_id\":\"%s\",\"expires_at\":\"%s\",\"reconnect_limit\":%u}",
        reply->token,reply->desktop_type,reply->resource_id,reply->expires_at,reply->reconnect_limit);
    else {
        const char *detail=reply&&reply->detail?reply->detail:status==400U?"request framing not qualified":
            status==401U?"not authorized":status==404U?"resource not found: unsupported route":
            status==413U?"payload too large: desktop grant payload too large":status==431U?"headers too large":
            status==501U?"desktop request framing not qualified":"internal server error";
        n=snprintf(body,sizeof(body),"{\"detail\":\"%s\"}",detail);
    }
    int h=status==204U?snprintf(head,sizeof(head),"HTTP/1.1 204 No Content\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"):
        n>0&&(size_t)n<sizeof(body)?snprintf(head,sizeof(head),"HTTP/1.1 %u %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",status,reason,n):-1;
    bool ok=h>0&&(size_t)h<sizeof(head)&&send_all(p->fd,head,(size_t)h,&p->stop,p->deadline)&&send_all(p->fd,body,(size_t)n,&p->stop,p->deadline);
    vr_crypto_clear(body,sizeof(body));vr_crypto_clear(head,sizeof(head));return ok;
}
/* Scope is supplied out of band by the qualified disposable fixture
 * parent, never by incoming HTTP. Three big-endian u16 lengths, each
 * followed by exactly that many printable bytes; then EOF on control TX.
 * Control and HTTP socket identities must be distinct. No production
 * proxy authority is implied by this synthetic delegated scope. */
typedef struct {char data[3][VR_DESKTOP_GRANT_URI_MAX];vr_desktop_grants_proxy_headers h;} scope_record;
static bool control_read(permit_context *p,void *dst,size_t n){
    unsigned char *at=dst;
    while(n&&ready(p->control,POLLIN,&p->stop,p->deadline)){
        ssize_t k=recv(p->control,at,n,MSG_DONTWAIT);
        if(k<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;
        if(k<=0)return false;
        at+=k;n-=(size_t)k;
    }
    return !n&&live(&p->stop,p->deadline);
}
static bool control_scope(permit_context *p,scope_record *r){
    vr_desktop_span spans[3]={{0}};
    for(size_t i=0;i<3U;++i){
        unsigned char len[2];
        if(!control_read(p,len,sizeof(len)))return false;
        size_t n=(size_t)len[0]*256U+len[1];
        if(n>sizeof(r->data[i])||(n&&!control_read(p,r->data[i],n)))return false;
        for(size_t j=0;j<n;++j)if((unsigned char)r->data[i][j]<32U||(unsigned char)r->data[i][j]>=127U)return false;
        spans[i]=(vr_desktop_span){r->data[i],n};
    }
    char extra;
    if(!ready(p->control,POLLIN,&p->stop,p->deadline)||recv(p->control,&extra,1U,MSG_DONTWAIT)!=0)return false;
    r->h=(vr_desktop_grants_proxy_headers){spans[0],spans[1],spans[2],1U,spans[1].length?1U:0U,spans[2].length?1U:0U};
    return owned_peer(p->control,p->parent);
}
static int serve(permit_context *p,vr_db_pool *db){
    frame *f=calloc(1,sizeof(*f));
    if(!f)return 2;
    init(f);vr_desktop_span cookies[NC];size_t count=0,length=0;vr_desktop_grants_reply grant={0};
    int status=read_head(f,p->fd,&p->stop,p->deadline);
    bool authorize=p->control>=0;
    scope_record scope={0};
    if(!status)status=classify(f,cookies,&count,&length,authorize);
    /* All request facts come from the raw frame, never JSON or headers
     * claiming an authority. db_owner was independently provisioned. */
    const vr_desktop_grants_gate gate={VR_DESKTOP_GRANTS_ISOLATED_FIXTURE,true,true,authorize};
    if(!status){
        if(!owned_peer(p->fd,p->parent)||!endpoint_current(p->db)||!live(&p->stop,p->deadline))status=-1;
        else {
            unsigned pre=vr_desktop_grants_preflight(db,FIXTURE_SECRET,&gate,cookies,count);
            if(pre!=200U)status=(int)pre;
            else if(authorize){if(!control_scope(p,&scope))status=400;}
            else if(length>VR_DESKTOP_GRANT_BODY_MAX)status=413;
            else {f->auth=true;status=read_body(f,p->fd,&p->stop,p->deadline,length);}
        }
    }
    bool attempted=false;
    if(!status){
        if(!permit(p))status=-1;
        else {
            attempted=true;
            if(authorize)status=(int)vr_desktop_grants_authorize_guarded(db,FIXTURE_SECRET,&gate,cookies,count,&scope.h,permit,p,p->db->marker,&grant);
            else status=(int)vr_desktop_grants_issue_guarded(db,FIXTURE_SECRET,&gate,cookies,count,
                (vr_desktop_span){f->body,f->body_n},permit,p,p->db->marker,&grant);
        }
    }
    /* Never disclose a durable effect under a stale parent/DB epoch.
     * Early no-effect errors still need not consume unread client body. */
    if(attempted&&!permit(p))status=-1;
    int rc=status<0||!respond(p,(unsigned)status,&grant)?1:0;
    vr_desktop_grants_reply_clear(&grant);vr_crypto_clear(&scope,sizeof(scope));
    if(f->body){vr_crypto_clear(f->body,f->body_cap?f->body_cap:1U);free(f->body);}
    vr_crypto_clear(f,sizeof(*f));free(f);return rc;
}
int main(int argc,char **argv){
    if((argc!=2&&argc!=3)||!private_net())return 2;
    char *end=NULL;long supplied=strtol(argv[1],&end,10);
    if(!end||*end||supplied<3||supplied>INT_MAX)return 2;
    int fd=(int)supplied;pid_t parent=getppid();
    if(!owned_peer(fd,parent))return 2;
    int control=-1;
    if(argc==3){
        end=NULL;long other=strtol(argv[2],&end,10);
        if(!end||*end||other<3||other>INT_MAX||other==supplied)return 2;
        control=(int)other;struct stat a,b;
        if(!owned_peer(control,parent)||fstat(fd,&a)||fstat(control,&b)||
           (a.st_dev==b.st_dev&&a.st_ino==b.st_ino))return 2;
    }
    const char *url=getenv("VR_DESKTOP_B93_FIXTURE_DATABASE_URL"),*marker=getenv("VR_DESKTOP_B93_FIXTURE_MARKER");
    db_owner authority={.root=-1,.pg=-1};vr_db_pool *db=NULL;
    if(!owned_db(url,marker,&authority,&db))return 2;
    int64_t now=clock_ms();
    permit_context context={.fd=fd,.control=control,.parent=parent,.deadline=now>=0?now+15000:-1,.db=&authority};
    atomic_init(&context.stop,false);
    int result=now<0?2:serve(&context,db);
    if(control>=0)close(control);close(fd);vr_db_pool_close(db);owner_close(&authority);return result;
}
