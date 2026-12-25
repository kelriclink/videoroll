#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_fetch_lifecycle.h"
#include "videoroll/youtube_rss_transport.h"
#include <curl/curl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define FIELD_MAX 256U
typedef struct {
    vr_egress_response_field fields[FIELD_MAX];
    size_t used;
} owned_headers;
struct vr_egress_lifecycle {
    vr_egress_life_state phase;
    vr_egress_fetch_payload payload;
    vr_egress_target target;
    struct sockaddr_storage pin;
    char current[VR_EGRESS_URL_LIMIT+1U]; /* original first URL vs normalized subsequent URL */
    size_t current_len;
    int64_t deadline;
    unsigned hop,code;
    owned_headers headers;
    vr_egress_response_body body;
    char *answer;
    vr_egress_fetch_error terminal;
};
static bool authorized(const vr_egress_lifecycle_gate *g){
#if defined(VR_EGRESS_REVIEWED_LIFECYCLE_FIXTURE_ONLY) && VR_EGRESS_REVIEWED_LIFECYCLE_FIXTURE_ONLY == 1
    return g&&g->trusted_raw_target&&g->ordered_internal_auth&&g->isolated_synthetic_events;
#else
    (void)g;return false;
#endif
}
static bool error(vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(e)*e=(vr_egress_fetch_error){status,detail};
    return false;
}
static void clear_headers(owned_headers *h){
    for(size_t i=0;i<h->used;i++){
        free((void*)h->fields[i].name);free((void*)h->fields[i].value);
    }
    memset(h,0,sizeof(*h));
}
static bool fail(vr_egress_lifecycle *s,vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(s&&s->phase!=VR_EGRESS_LIFE_FAILED){
        s->terminal=(vr_egress_fetch_error){status,detail};
        s->phase=VR_EGRESS_LIFE_FAILED;
        memset(&s->pin,0,sizeof(s->pin));
        clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
        free(s->answer);s->answer=NULL;
    }
    if(s&&s->terminal.status)return error(e,s->terminal.status,s->terminal.detail);
    return error(e,status,detail);
}
static bool failed(vr_egress_lifecycle *s,vr_egress_fetch_error *e){return fail(s,e,502U,"egress fetch failed");}
static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+(int64_t)(t.tv_nsec/1000000L);
}
static bool alive(vr_egress_lifecycle *s,vr_egress_fetch_error *e){
    if(!s)return failed(NULL,e);
    if(s->phase==VR_EGRESS_LIFE_FAILED)return fail(s,e,s->terminal.status,s->terminal.detail);
    int64_t now=now_ms();
    if(now<0||now>=s->deadline)return failed(s,e);
    if(e)*e=(vr_egress_fetch_error){200U,NULL};
    return true;
}
static bool begin_core(const char *raw,size_t len,vr_egress_lifecycle **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(NULL,e);
    /* Existing typed body parser enforces 32 KiB before any target operation,
     * original request defaults/limits/header typing. No DNS in this stage. */
    vr_egress_lifecycle *s=calloc(1,sizeof(*s));
    if(!s)return failed(NULL,e);
    vr_egress_fetch_error rejected;
    if(!vr_egress_fetch_parse(raw,len,&s->payload,&rejected)){
        vr_egress_lifecycle_free(s);return error(e,rejected.status,rejected.detail);
    }
    int64_t now=now_ms();
    int64_t duration=(int64_t)(s->payload.timeout*1000.0);
    if(now<0||duration<100||duration>60000||now>INT64_MAX-duration){
        vr_egress_lifecycle_free(s);return failed(NULL,e);
    }
    s->deadline=now+duration;
    vr_egress_rejection denial;
    if(!vr_egress_target_candidate(s->payload.url,s->payload.url_len,&s->target,&denial)){
        vr_egress_lifecycle_free(s);return error(e,denial.status,denial.detail);
    }
    memcpy(s->current,s->payload.url,s->payload.url_len);s->current_len=s->payload.url_len;
    /* Preserve trimmed allowlisted defaults + explicit safe header overrides,
     * drop arbitrary fields and all Connection nominations before any seam. */
    vr_egress_fetch_safe_headers(&s->payload);
    if(!vr_egress_response_body_init(&s->body,(size_t)s->payload.max_bytes)){
        vr_egress_lifecycle_free(s);return failed(NULL,e);
    }
    s->phase=VR_EGRESS_LIFE_NEEDS_ANSWERS;
    if(!alive(s,e)){vr_egress_lifecycle_free(s);return false;}
    *out=s;return true;
}
bool vr_egress_lifecycle_begin(const vr_egress_lifecycle_gate *gate,const char *raw,size_t len,
    vr_egress_lifecycle **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(NULL,e);
    if(!authorized(gate))return error(e,501U,"C egress fetch is not migrated yet");
    return begin_core(raw,len,out,e);
}
vr_egress_life_state vr_egress_lifecycle_state(const vr_egress_lifecycle *s){return s?s->phase:VR_EGRESS_LIFE_FAILED;}
bool vr_egress_lifecycle_hop(vr_egress_lifecycle *s,vr_egress_hop_view *view,vr_egress_fetch_error *e){
    if(!view)return failed(s,e);
    memset(view,0,sizeof(*view));
    if(!alive(s,e))return false;
    if(s->phase!=VR_EGRESS_LIFE_NEEDS_ANSWERS&&s->phase!=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS)return failed(s,e);
    int64_t now=now_ms();
    if(now<0||now>=s->deadline)return failed(s,e);
    *view=(vr_egress_hop_view){&s->target,s->payload.fields,s->payload.count,
        s->phase==VR_EGRESS_LIFE_NEEDS_PEER_HEADERS?&s->pin:NULL,s->deadline-now,s->hop};
    return true;
}
bool vr_egress_lifecycle_answers(vr_egress_lifecycle *s,unsigned hop,const struct sockaddr_storage *list,size_t n,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_NEEDS_ANSWERS)return failed(s,e);
    struct sockaddr_storage selected;
    vr_egress_rejection denial;
    if(s->target.literal){
        if(list||n)return failed(s,e); /* no resolver for literals */
        list=&s->target.address;n=1U;
    }
    if(!vr_egress_validate_answers(&s->target,list,n,&selected,&denial))return fail(s,e,denial.status,denial.detail);
    if(!alive(s,e))return false;
    s->pin=selected;s->phase=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS;
    return true;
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
/* Conservative relative/absolute location join. Explicitly reject ambiguous
 * raw bytes/schemes/authority BEFORE curl can normalize them; final candidate
 * is parsed/validated from exactly the resolved URL. No client or dial. */
static bool redirect_join(vr_egress_lifecycle *s,const vr_egress_response_field *location,vr_egress_fetch_error *e){
    if(!location||location->value_len>VR_EGRESS_URL_LIMIT)return fail(s,e,403U,"egress redirect URL invalid");
    char raw[VR_EGRESS_URL_LIMIT+1U];
    size_t n=location->value_len;
    for(size_t i=0;i<n;i++){
        unsigned char c=location->value[i];
        if(c<=0x20U||c>=0x7fU||c=='\\'||c=='#')return fail(s,e,403U,"egress redirect URL invalid");
        raw[i]=(char)c;
    }
    raw[n]=0;
    /* Absolute/scheme-relative destinations are checked before normalization
     * as well. Relative path colon in first segment could be a scheme. */
    const char *first=strpbrk(raw,"/:?");
    bool absolute=first&&*first==':',relative_authority=n>=2U&&raw[0]=='/'&&raw[1]=='/';
    vr_egress_target candidate;
    vr_egress_rejection denied;
    char input[VR_EGRESS_URL_LIMIT+1U];
    if(absolute){
        if(!vr_egress_target_candidate(raw,n,&candidate,&denied))return fail(s,e,denied.status,denied.detail);
    }else if(relative_authority){
        const char *scheme=s->target.https?"https:":"http:";size_t z=strlen(scheme);
        if(n>VR_EGRESS_URL_LIMIT-z)return fail(s,e,403U,"egress redirect URL invalid");
        memcpy(input,scheme,z);memcpy(input+z,raw,n+1U);
        if(!vr_egress_target_candidate(input,z+n,&candidate,&denied))return fail(s,e,denied.status,denied.detail);
    }
    CURLU *url=curl_url();char *joined=NULL;
    bool ok=url&&curl_url_set(url,CURLUPART_URL,s->target.canonical_url,CURLU_DISALLOW_USER)==CURLUE_OK&&
        (!n||curl_url_set(url,CURLUPART_URL,raw,CURLU_DISALLOW_USER)==CURLUE_OK)&&
        curl_url_get(url,CURLUPART_URL,&joined,0U)==CURLUE_OK;
    if(!ok){curl_free(joined);if(url)curl_url_cleanup(url);return fail(s,e,403U,"egress redirect URL invalid");}
    size_t size=strlen(joined);
    ok=vr_egress_target_candidate(joined,size,&candidate,&denied);
    if(ok){
        memcpy(s->current,joined,size+1U);s->current_len=size;s->target=candidate;
    }
    curl_free(joined);curl_url_cleanup(url);
    if(!ok)return fail(s,e,denied.status,denied.detail);
    if(!alive(s,e))return false;
    memset(&s->pin,0,sizeof(s->pin));++s->hop;s->phase=VR_EGRESS_LIFE_NEEDS_ANSWERS;
    return true;
}
static bool copy_headers(owned_headers *out,const vr_egress_response_field *fields,size_t count){
    /* Shared header plan already proves count and aggregate bounds. */
    for(size_t i=0;i<count;i++){
        char *name=malloc(fields[i].name_len+1U);
        unsigned char *value=malloc(fields[i].value_len+1U);
        if(!name||!value){free(name);free(value);clear_headers(out);return false;}
        memcpy(name,fields[i].name,fields[i].name_len);name[fields[i].name_len]=0;
        memcpy(value,fields[i].value,fields[i].value_len);value[fields[i].value_len]=0;
        out->fields[out->used++]=(vr_egress_response_field){name,fields[i].name_len,value,fields[i].value_len};
    }
    return true;
}
static bool project(vr_egress_lifecycle *s,const vr_egress_response_field *fields,size_t count,vr_egress_fetch_error *e){
    vr_egress_fetch_error denied;
    if(!vr_egress_response_project(s->code,s->current,s->current_len,fields,count,s->hop,s->payload.redirects,&s->body,&s->answer,&denied))
        return fail(s,e,denied.status,denied.detail);
    if(!alive(s,e))return false;
    memset(&s->pin,0,sizeof(s->pin));clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
    s->phase=VR_EGRESS_LIFE_COMPLETE;return true;
}
bool vr_egress_lifecycle_headers(vr_egress_lifecycle *s,unsigned hop,const struct sockaddr_storage *peer,
    bool original_authority_verified,unsigned status,const vr_egress_response_field *fields,size_t count,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS)return failed(s,e);
    if(!same_peer(&s->pin,peer))return fail(s,e,403U,"egress socket peer does not match verified IP");
    if(!original_authority_verified)return failed(s,e);
    if(status<200U||status>599U)return failed(s,e); /* final status only; no 1xx/trailers */
    vr_egress_headers_plan plan;const vr_egress_response_field *location=NULL;vr_egress_fetch_error denied;
    if(!vr_egress_response_header_plan(status,fields,count,s->hop,s->payload.redirects,&plan,&location,&denied))
        return fail(s,e,denied.status,denied.detail);
    if(plan==VR_EGRESS_HEADERS_REDIRECT)return redirect_join(s,location,e);
    s->code=status;
    if(plan==VR_EGRESS_HEADERS_EMPTY)return project(s,fields,count,e);
    if(!copy_headers(&s->headers,fields,count))return failed(s,e);
    if(!alive(s,e))return false;
    s->phase=VR_EGRESS_LIFE_BODY;return true;
}
bool vr_egress_lifecycle_chunk(vr_egress_lifecycle *s,unsigned hop,const unsigned char *bytes,size_t len,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_BODY||!vr_egress_response_body_append(&s->body,bytes,len))return failed(s,e);
    if(s->body.truncated)s->phase=VR_EGRESS_LIFE_LIMIT_STOP;
    return alive(s,e);
}
bool vr_egress_lifecycle_finish(vr_egress_lifecycle *s,unsigned hop,vr_egress_end end,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||!((s->phase==VR_EGRESS_LIFE_BODY&&end==VR_EGRESS_END_EOF)||
        (s->phase==VR_EGRESS_LIFE_LIMIT_STOP&&end==VR_EGRESS_END_LIMIT_ABORT)))return failed(s,e);
    return project(s,s->headers.fields,s->headers.used,e);
}
bool vr_egress_lifecycle_take(vr_egress_lifecycle *s,char **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(s,e);
    if(!alive(s,e))return false;
    if(s->phase!=VR_EGRESS_LIFE_COMPLETE||!s->answer)return failed(s,e);
    *out=s->answer;s->answer=NULL;return true;
}
void vr_egress_lifecycle_cancel(vr_egress_lifecycle *s){if(s)(void)failed(s,NULL);}
void vr_egress_lifecycle_free(vr_egress_lifecycle *s){
    if(!s)return;
    clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
    vr_egress_fetch_clear(&s->payload);free(s->answer);free(s);
}

/* B126: owning transport draft. Never use the synthetic B105 gate as
 * real authority. The missing operator must hold authenticated raw ingress,
 * standalone process/permit and resolver-job ownership until release. */
typedef struct egress_transport_lease egress_transport_lease;
typedef struct {
    vr_egress_target target;
    unsigned hop;
    size_t count;
    struct sockaddr_storage addresses[VR_EGRESS_ADDRESS_LIMIT];
} egress_owned_answers;
typedef struct {
    egress_transport_lease *(*acquire)(const atomic_bool *);
    bool (*resolve)(egress_transport_lease *,const vr_egress_target *,unsigned,
                    int64_t,const atomic_bool *,egress_owned_answers *);
    /* Must independently attest exact completed/reaped resolver ownership,
     * input hostname/port and hop, bounded complete frame and no stale job.
     * Mere matching caller-supplied fields is not an implementation. */
    bool (*verify_owned)(egress_transport_lease *,const egress_owned_answers *);
    void (*release)(egress_transport_lease *);
} egress_transport_operator;
static bool transport_authority(void){return false;}
static const egress_transport_operator *transport_operator(void){return NULL;}
#define TRANSPORT_HEADER_MAX (128U*1024U)
typedef struct {
    vr_egress_lifecycle *life;
    vr_egress_target target;
    struct sockaddr_storage pin;
    unsigned hop,status;
    CURL *curl;
    const atomic_bool *cancel;
    vr_egress_fetch_error *error;
    owned_headers headers;
    size_t header_bytes;
    unsigned interim, sockets;
    curl_socket_t fd; /* owned and closed exclusively by curl */
    bool have_status,final,header_stop,limit_stop,bad;
} egress_connection;
static bool connection_alive(egress_connection *c){
    if(c->bad)return false;
    if((c->cancel&&atomic_load(c->cancel))||!alive(c->life,c->error)){
        c->bad=true;return false;
    }
    return true;
}
static size_t connection_bad(egress_connection *c){
    c->bad=true;
    (void)failed(c->life,c->error);
    return 0;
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
static curl_socket_t connection_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    egress_connection *c=opaque;
    return connection_alive(c)?pinned_socket(&c->pin,&c->sockets,&c->fd,purpose,a):CURL_SOCKET_BAD;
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
static bool actual_peer(egress_connection *c,struct sockaddr_storage *peer){
    return pinned_peer(c->curl,&c->target,&c->pin,c->sockets,c->fd,c->status,peer);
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
static size_t connection_header(char *p,size_t size,size_t nmemb,void *opaque){
    egress_connection *c=opaque;
    if(!connection_alive(c)||(size&&nmemb>SIZE_MAX/size))return connection_bad(c);
    size_t n=size*nmemb;
    if(c->final||n<2U||n>TRANSPORT_HEADER_MAX-c->header_bytes||
       p[n-2U]!='\r'||p[n-1U]!='\n'||memchr(p,0,n))return connection_bad(c);
    c->header_bytes+=n;n-=2U;
    if(n>=5U&&!memcmp(p,"HTTP/",5U)){
        if(c->have_status||n<12U||(memcmp(p,"HTTP/1.1 ",9U)&&memcmp(p,"HTTP/1.0 ",9U))||
           p[9]<'1'||p[9]>'5'||p[10]<'0'||p[10]>'9'||p[11]<'0'||p[11]>'9'||
           (n>12U&&p[12]!=' '))return connection_bad(c);
        c->status=(unsigned)(p[9]-'0')*100U+(unsigned)(p[10]-'0')*10U+(unsigned)(p[11]-'0');
        c->have_status=true;return size*nmemb;
    }
    if(!c->have_status)return connection_bad(c);
    if(!n){
        if(c->status<200U){
            if(c->status==101U||++c->interim>8U)return connection_bad(c);
            clear_headers(&c->headers);c->have_status=false;return size*nmemb;
        }
        struct sockaddr_storage peer;
        if(!actual_peer(c,&peer))return connection_bad(c);
        c->final=true;
        /* No body bytes reach B105 without actual fixed peer + TLS verification. */
        if(!vr_egress_lifecycle_headers(c->life,c->hop,&peer,true,c->status,
                c->headers.fields,c->headers.used,c->error)){
            c->bad=true;return 0;
        }
        vr_egress_life_state state=vr_egress_lifecycle_state(c->life);
        if(state==VR_EGRESS_LIFE_NEEDS_ANSWERS||state==VR_EGRESS_LIFE_COMPLETE){
            c->header_stop=true;return 0; /* deliberate abort before redirect/empty body */
        }
        return state==VR_EGRESS_LIFE_BODY?size*nmemb:connection_bad(c);
    }
    if(c->headers.used>=FIELD_MAX)return connection_bad(c);
    size_t colon=0;
    while(colon<n&&p[colon]!=':'){
        if(!header_name_byte((unsigned char)p[colon]))return connection_bad(c);
        ++colon;
    }
    if(!colon||colon==n)return connection_bad(c);
    size_t lo=colon+1U,hi=n;
    while(lo<hi&&(p[lo]==' '||p[lo]=='\t'))++lo;
    while(hi>lo&&(p[hi-1U]==' '||p[hi-1U]=='\t'))--hi;
    for(size_t i=lo;i<hi;i++){
        unsigned char ch=(unsigned char)p[i];
        if((ch<32U&&ch!=9U)||ch==127U)return connection_bad(c);
    }
    char *name=malloc(colon+1U);
    unsigned char *value=malloc(hi-lo+1U);
    if(!name||!value){free(name);free(value);return connection_bad(c);}
    memcpy(name,p,colon);name[colon]=0;memcpy(value,p+lo,hi-lo);value[hi-lo]=0;
    c->headers.fields[c->headers.used++]=(vr_egress_response_field){name,colon,value,hi-lo};
    return size*nmemb;
}
static size_t connection_body(char *p,size_t size,size_t nmemb,void *opaque){
    egress_connection *c=opaque;
    if(!connection_alive(c)||(size&&nmemb>SIZE_MAX/size)||!c->final||c->header_stop||c->limit_stop)
        return connection_bad(c);
    size_t n=size*nmemb;
    if(!vr_egress_lifecycle_chunk(c->life,c->hop,(const unsigned char *)p,n,c->error)){
        c->bad=true;return 0;
    }
    if(vr_egress_lifecycle_state(c->life)==VR_EGRESS_LIFE_LIMIT_STOP){c->limit_stop=true;return 0;}
    return n;
}
static int connection_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t d,curl_off_t f){
    (void)a;(void)b;(void)d;(void)f;return connection_alive(opaque)?0:1;
}
static bool add_request_headers(const vr_egress_hop_view *view,struct curl_slist **out){
    static const char *const allowed[]={"accept","user-agent","accept-language"};
    bool has_accept=false;
    for(size_t i=0;i<view->field_count;i++){
        const char *name=view->fields[i].name,*value=view->fields[i].value;
        bool match=false;
        if(!name||!value)return false;
        for(size_t j=0;j<sizeof(allowed)/sizeof(*allowed);j++)
            if(!strcmp(name,allowed[j]))match=true;
        size_t nl=strlen(name),vl=strlen(value);
        if(!match||!vl||nl>63U||vl>1024U||strpbrk(value,"\r\n"))return false;
        if(!strcmp(name,"accept"))has_accept=true;
        char line[4164U];
        int n=snprintf(line,sizeof(line),"%s: %s",name,value);
        if(n<0||(size_t)n>=sizeof(line))return false;
        struct curl_slist *next=curl_slist_append(*out,line);
        if(!next)return false;*out=next;
    }
    /* Curl otherwise invents the default Accept wildcard when caller nominated and B105
     * removed Accept. Empty directive suppresses that automatic header. */
    if(!has_accept){struct curl_slist *next=curl_slist_append(*out,"Accept:");
        if(!next)return false;*out=next;}
    return true;
}
static bool exchange(vr_egress_lifecycle *life,const vr_egress_hop_view *view,
    const atomic_bool *cancel,vr_egress_fetch_error *e){
    if(!view||!view->target||!view->pin||view->remaining_ms<=0||view->remaining_ms>60000||
       view->field_count>18U)return failed(life,e);
    egress_connection c={.life=life,.target=*view->target,.pin=*view->pin,.hop=view->hop,
        .cancel=cancel,.error=e,.fd=CURL_SOCKET_BAD};
    struct curl_slist *resolved=NULL,*headers=NULL;
    bool ok=false;
    if(!vr_egress_public_address(&c.pin)||!connection_alive(&c))return failed(life,e);
    c.curl=curl_easy_init();if(!c.curl)goto done;
    if(!fixed_resolve_list(&c.target,&c.pin,&resolved))goto done;
    if(!add_request_headers(view,&headers))goto done;
#define EGRESS_OPT(k,v) do{if(curl_easy_setopt(c.curl,k,v)!=CURLE_OK)goto done;}while(0)
    EGRESS_OPT(CURLOPT_URL,c.target.canonical_url);EGRESS_OPT(CURLOPT_HTTPGET,1L);
    EGRESS_OPT(CURLOPT_PROTOCOLS_STR,c.target.https?"https":"http");
    EGRESS_OPT(CURLOPT_REDIR_PROTOCOLS_STR,c.target.https?"https":"http");EGRESS_OPT(CURLOPT_FOLLOWLOCATION,0L);
    EGRESS_OPT(CURLOPT_PROXY,"");EGRESS_OPT(CURLOPT_NOPROXY,"*");
    EGRESS_OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);EGRESS_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);
    EGRESS_OPT(CURLOPT_SSL_VERIFYPEER,1L);EGRESS_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    EGRESS_OPT(CURLOPT_FRESH_CONNECT,1L);EGRESS_OPT(CURLOPT_FORBID_REUSE,1L);
    EGRESS_OPT(CURLOPT_RESOLVE,resolved);
    EGRESS_OPT(CURLOPT_OPENSOCKETFUNCTION,connection_socket);EGRESS_OPT(CURLOPT_OPENSOCKETDATA,&c);
    EGRESS_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    EGRESS_OPT(CURLOPT_PATH_AS_IS,1L);
    EGRESS_OPT(CURLOPT_HTTP_CONTENT_DECODING,0L);EGRESS_OPT(CURLOPT_HTTPHEADER,headers);
    EGRESS_OPT(CURLOPT_NOSIGNAL,1L);EGRESS_OPT(CURLOPT_CONNECTTIMEOUT_MS,(long)view->remaining_ms);
    EGRESS_OPT(CURLOPT_TIMEOUT_MS,(long)view->remaining_ms);
    EGRESS_OPT(CURLOPT_HEADERFUNCTION,connection_header);EGRESS_OPT(CURLOPT_HEADERDATA,&c);
    EGRESS_OPT(CURLOPT_WRITEFUNCTION,connection_body);EGRESS_OPT(CURLOPT_WRITEDATA,&c);
    EGRESS_OPT(CURLOPT_NOPROGRESS,0L);EGRESS_OPT(CURLOPT_XFERINFOFUNCTION,connection_progress);
    EGRESS_OPT(CURLOPT_XFERINFODATA,&c);
#undef EGRESS_OPT
    if(!connection_alive(&c))goto done;
    CURLcode rc=curl_easy_perform(c.curl);
    if(!connection_alive(&c)||!c.final)goto done;
    if(c.header_stop&&rc==CURLE_WRITE_ERROR&&!c.limit_stop){
        vr_egress_life_state state=vr_egress_lifecycle_state(life);
        ok=state==VR_EGRESS_LIFE_NEEDS_ANSWERS||state==VR_EGRESS_LIFE_COMPLETE;
    }else if(c.limit_stop&&rc==CURLE_WRITE_ERROR&&!c.header_stop){
        ok=vr_egress_lifecycle_finish(life,c.hop,VR_EGRESS_END_LIMIT_ABORT,e);
    }else if(rc==CURLE_OK&&!c.header_stop&&!c.limit_stop){
        ok=vr_egress_lifecycle_finish(life,c.hop,VR_EGRESS_END_EOF,e);
    }
done:
    if(c.curl)curl_easy_cleanup(c.curl);
    curl_slist_free_all(resolved);curl_slist_free_all(headers);clear_headers(&c.headers);
    if(!ok)return failed(life,e);return true;
}
bool vr_egress_fetch_execute_draft(const char *raw,size_t n,const atomic_bool *cancel,
                                  char **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(NULL,e);
    if(!transport_authority())return error(e,501U,"C egress fetch transport is not qualified");
    const egress_transport_operator *op=transport_operator();
    if(!op||!op->acquire||!op->resolve||!op->verify_owned||!op->release)
        return error(e,501U,"C egress transport owner is not qualified");
    /* Future private owner must itself prove authorized raw/auth ingress,
     * standalone fetch/DNS semaphore residence and initialized curl runtime.
     * No callback or gate supplied by an HTTP request. */
    egress_transport_lease *lease=op->acquire(cancel);
    if(!lease)return failed(NULL,e);
    vr_egress_lifecycle *life=NULL;bool ok=false;
    if(!begin_core(raw,n,&life,e))goto done;
    while(vr_egress_lifecycle_state(life)==VR_EGRESS_LIFE_NEEDS_ANSWERS){
        if(cancel&&atomic_load(cancel))goto done;
        vr_egress_hop_view view;
        if(!vr_egress_lifecycle_hop(life,&view,e))goto done;
        unsigned hop=view.hop;
        if(view.target->literal){
            if(!vr_egress_lifecycle_answers(life,hop,NULL,0,e))goto done;
        }else{
            egress_owned_answers answers={0};
            vr_egress_target exact=*view.target;
            if(!op->resolve(lease,&exact,hop,life->deadline,cancel,&answers)||
               !op->verify_owned(lease,&answers)||answers.hop!=hop||
               memcmp(answers.target.host,exact.host,sizeof(exact.host))||answers.target.port!=exact.port||
               memcmp(answers.target.canonical_url,exact.canonical_url,sizeof(exact.canonical_url))||
               answers.target.https!=exact.https||answers.target.literal!=exact.literal||
               answers.count>VR_EGRESS_ADDRESS_LIMIT||!answers.count||
               (cancel&&atomic_load(cancel)))goto done;
            if(!vr_egress_lifecycle_answers(life,hop,answers.addresses,answers.count,e))goto done;
        }
        if(!vr_egress_lifecycle_hop(life,&view,e)||!exchange(life,&view,cancel,e))goto done;
    }
    if(cancel&&atomic_load(cancel))goto done;
    ok=vr_egress_lifecycle_take(life,out,e);
done:
    if(!ok&&life)(void)failed(life,e);
    vr_egress_lifecycle_free(life);op->release(lease);return ok;
}

/* B153: separate fixed official YouTube Atom feed transport. The B126
 * resolver/lease shape and exact pin/peer code are reused, NOT the /fetch
 * request parser, redirect, MIME or body/JSON policy and NOT its authority. */
#define RSS_BODY_MAX (2U*1024U*1024U)
typedef struct {
    /* A future private owner binds the exact source claim and proves the
     * original runtime settings are direct, default UA, no real proxy.
     * It owns initialized TLS runtime, scoped resolver/permit and cleanup.
     * Neither a route handler nor caller boolean may supply these facts. */
    bool (*qualified_claim)(const vr_youtube_subscription_due *,const vr_youtube_subscription_intent *);
    egress_transport_operator transport;
} rss_transport_owner;
static bool rss_authority(void){return false;}
static const rss_transport_owner *rss_owner(void){return NULL;}
typedef enum {RSS_HELD=0,RSS_TRANSFER_FAILED,RSS_DELIVERY_READY} rss_wire_outcome;
typedef struct {
    vr_egress_target target;
    struct sockaddr_storage pin;
    const atomic_bool *cancel;
    int64_t deadline;
    CURL *curl;
    curl_socket_t fd;
    unsigned sockets,status,interim,fields;
    size_t header_bytes,used;
    unsigned char *body;
    uint64_t content_length;
    bool have_status,final,header_stop,overflow,unsafe,expired,have_length,have_chunked;
} rss_connection;
static bool rss_active(rss_connection *c){
    if(c->unsafe||c->expired)return false;
    if(c->cancel&&atomic_load(c->cancel)){c->unsafe=true;return false;}
    int64_t now=now_ms();
    if(now<0){c->unsafe=true;return false;}
    if(now>=c->deadline){c->expired=true;return false;}
    return true;
}
static curl_socket_t rss_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    rss_connection *c=opaque;
    if(!rss_active(c))return CURL_SOCKET_BAD;
    curl_socket_t fd=pinned_socket(&c->pin,&c->sockets,&c->fd,purpose,a);
    /* Even a failed socket setup is not a verified ordinary feed error;
     * a rejected attempted replacement/address must never be hidden. */
    if(fd==CURL_SOCKET_BAD)c->unsafe=true;
    return fd;
}
static size_t rss_bad(rss_connection *c){c->unsafe=true;return 0;}
static size_t rss_header(char *p,size_t size,size_t nmemb,void *opaque){
    rss_connection *c=opaque;
    if(!rss_active(c))return 0;
    if(size&&nmemb>SIZE_MAX/size)return rss_bad(c);
    size_t wire=size*nmemb;
    if(c->final||wire<2U||wire>TRANSPORT_HEADER_MAX-c->header_bytes||
       p[wire-2U]!='\r'||p[wire-1U]!='\n'||memchr(p,0,wire))return rss_bad(c);
    c->header_bytes+=wire;
    size_t n=wire-2U;
    if(n>=5U&&!memcmp(p,"HTTP/",5U)){
        if(c->have_status||n<12U||(memcmp(p,"HTTP/1.1 ",9U)&&memcmp(p,"HTTP/1.0 ",9U))||
           p[9]<'1'||p[9]>'5'||p[10]<'0'||p[10]>'9'||p[11]<'0'||p[11]>'9'||
           (n>12U&&p[12]!=' '))return rss_bad(c);
        for(size_t k=13U;k<n;k++)if((unsigned char)p[k]<32U||(unsigned char)p[k]==127U)return rss_bad(c);
        c->status=(unsigned)(p[9]-'0')*100U+(unsigned)(p[10]-'0')*10U+(unsigned)(p[11]-'0');
        c->have_status=true;return wire;
    }
    if(!c->have_status)return rss_bad(c);
    if(!n){
        if(c->status<200U){
            if(c->status==101U||++c->interim>8U)return rss_bad(c);
            c->have_status=false;c->fields=0;c->have_length=false;c->have_chunked=false;c->content_length=0;return wire;
        }
        if(c->have_length&&c->have_chunked)return rss_bad(c);
        struct sockaddr_storage peer;
        if(!pinned_peer(c->curl,&c->target,&c->pin,c->sockets,c->fd,c->status,&peer))return rss_bad(c);
        c->final=true;
        /* Reqwest returns non-success before reading the body; no redirects,
         * no MIME gate, no parsing auth/cookie/Location response data. */
        if(c->status<200U||c->status>=300U){c->header_stop=true;return 0;}
        return wire;
    }
    if(++c->fields>FIELD_MAX)return rss_bad(c);
    size_t colon=0;while(colon<n&&p[colon]!=':'){
        if(!header_name_byte((unsigned char)p[colon]))return rss_bad(c);
        ++colon;
    }
    if(!colon||colon==n)return rss_bad(c);
    for(size_t k=colon+1U;k<n;k++){
        unsigned char ch=(unsigned char)p[k];
        if((ch<32U&&ch!=9U)||ch==127U)return rss_bad(c);
    }
    size_t lo=colon+1U,hi=n;
    while(lo<hi&&(p[lo]==' '||p[lo]=='\t'))++lo;
    while(hi>lo&&(p[hi-1U]==' '||p[hi-1U]=='\t'))--hi;
    /* Conservative H1 framing: no repeated or conflicting length/coding,
     * no coding chain, no trailers. Curl handles wire chunk decoding, not
     * entity content decoding. Hold ambiguous cases before any body. */
    if(colon==14U&&!strncasecmp(p,"content-length",14U)){
        if(c->have_length||c->have_chunked||lo==hi)return rss_bad(c);
        uint64_t length=0;for(size_t k=lo;k<hi;k++){
            if(p[k]<'0'||p[k]>'9')return rss_bad(c);
            unsigned digit=(unsigned)(p[k]-'0');
            if(length>(UINT64_MAX-digit)/10U)return rss_bad(c);
            length=length*10U+digit;
        }
        c->have_length=true;c->content_length=length;
    }else if(colon==17U&&!strncasecmp(p,"transfer-encoding",17U)){
        if(c->have_length||c->have_chunked||hi-lo!=7U||strncasecmp(p+lo,"chunked",7U))return rss_bad(c);
        c->have_chunked=true;
    }
    return wire;
}
static size_t rss_body(char *p,size_t size,size_t nmemb,void *opaque){
    rss_connection *c=opaque;
    if(!rss_active(c))return 0;
    if((size&&nmemb>SIZE_MAX/size)||!c->final||c->header_stop||c->overflow)return rss_bad(c);
    size_t n=size*nmemb;
    if(n>RSS_BODY_MAX-c->used){c->overflow=true;return 0;}
    if(n)memcpy(c->body+c->used,p,n);
    c->used+=n;return n;
}
static int rss_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t d,curl_off_t f){
    (void)a;(void)b;(void)d;(void)f;return rss_active(opaque)?0:1;
}
static bool rss_target(const vr_youtube_subscription_intent *intent,vr_egress_target *target){
    if(!intent||intent->phase!=VR_SUB_RSS)return false;
    const char *kind=intent->canonical_type;
    if(strcmp(kind,"channel")&&strcmp(kind,"playlist"))return false;
    const char *id=intent->canonical_id;size_t n=strnlen(id,sizeof(intent->canonical_id));
    if(n<8U||n>128U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char ch=(unsigned char)id[i];
        if(!((ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='_'||ch=='-'))return false;
    }
    char url[256];
    int written=snprintf(url,sizeof(url),"https://www.youtube.com/feeds/videos.xml?%s=%s",
        !strcmp(kind,"channel")?"channel_id":"playlist_id",id);
    vr_egress_rejection rejection={0};
    return written>0&&(size_t)written<sizeof(url)&&!strcmp(url,intent->derived_url)&&
        vr_egress_target_candidate(url,(size_t)written,target,&rejection)&&target->https&&!target->literal&&
        target->port==443&&!strcmp(target->host,"www.youtube.com")&&!strcmp(target->canonical_url,url);
}
static rss_wire_outcome rss_exchange(const vr_egress_target *target,const struct sockaddr_storage *pin,
    int64_t deadline,const atomic_bool *cancel,vr_source_provider_delivery *delivery,unsigned char **owned_body){
    static const char ua[]="Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
    rss_connection c={.target=*target,.pin=*pin,.deadline=deadline,.cancel=cancel,.fd=CURL_SOCKET_BAD};
    struct curl_slist *resolved=NULL;
    rss_wire_outcome result=RSS_HELD;
    if(!rss_active(&c)||!vr_egress_public_address(pin))return c.expired?RSS_TRANSFER_FAILED:RSS_HELD;
    c.body=malloc(RSS_BODY_MAX);if(!c.body)goto done;
    c.curl=curl_easy_init();if(!c.curl||!fixed_resolve_list(target,pin,&resolved))goto done;
    int64_t now=now_ms();if(now<0||now>=deadline||deadline-now>20000)goto done;
    long remaining=(long)(deadline-now);
#define RSS_OPT(k,v) do{if(curl_easy_setopt(c.curl,k,v)!=CURLE_OK)goto done;}while(0)
    RSS_OPT(CURLOPT_URL,target->canonical_url);RSS_OPT(CURLOPT_HTTPGET,1L);
    RSS_OPT(CURLOPT_PROTOCOLS_STR,"https");RSS_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    RSS_OPT(CURLOPT_FOLLOWLOCATION,0L);RSS_OPT(CURLOPT_PROXY,"");RSS_OPT(CURLOPT_NOPROXY,"*");
    RSS_OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);RSS_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);
    RSS_OPT(CURLOPT_HTTPAUTH,(long)CURLAUTH_NONE);RSS_OPT(CURLOPT_PROXYAUTH,(long)CURLAUTH_NONE);
    RSS_OPT(CURLOPT_SSL_VERIFYPEER,1L);RSS_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    RSS_OPT(CURLOPT_FRESH_CONNECT,1L);RSS_OPT(CURLOPT_FORBID_REUSE,1L);
    RSS_OPT(CURLOPT_RESOLVE,resolved);RSS_OPT(CURLOPT_OPENSOCKETFUNCTION,rss_socket);RSS_OPT(CURLOPT_OPENSOCKETDATA,&c);
    RSS_OPT(CURLOPT_USERAGENT,ua);RSS_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    RSS_OPT(CURLOPT_PATH_AS_IS,1L);RSS_OPT(CURLOPT_HTTP_CONTENT_DECODING,0L);
    RSS_OPT(CURLOPT_NOSIGNAL,1L);RSS_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining);RSS_OPT(CURLOPT_TIMEOUT_MS,remaining);
    RSS_OPT(CURLOPT_HEADERFUNCTION,rss_header);RSS_OPT(CURLOPT_HEADERDATA,&c);
    RSS_OPT(CURLOPT_WRITEFUNCTION,rss_body);RSS_OPT(CURLOPT_WRITEDATA,&c);
    RSS_OPT(CURLOPT_NOPROGRESS,0L);RSS_OPT(CURLOPT_XFERINFOFUNCTION,rss_progress);RSS_OPT(CURLOPT_XFERINFODATA,&c);
#undef RSS_OPT
    if(!rss_active(&c))goto done;
    CURLcode rc=curl_easy_perform(c.curl);
    if(c.unsafe||(cancel&&atomic_load(cancel)))goto done;
    int64_t completed=now_ms();if(completed<0)goto done;
    if(completed>=deadline)c.expired=true;
    if(c.header_stop&&c.final&&!c.overflow&&!c.expired&&rc==CURLE_WRITE_ERROR){
        delivery->transfer_completed=true;delivery->http_status=c.status;result=RSS_DELIVERY_READY;
    }else if(c.final&&!c.header_stop&&!c.overflow&&!c.expired&&rc==CURLE_OK){
        if(c.have_length&&c.content_length!=(uint64_t)c.used)goto done;
        delivery->transfer_completed=true;delivery->http_status=c.status;delivery->body=c.body;delivery->body_length=c.used;
        *owned_body=c.body;c.body=NULL;result=RSS_DELIVERY_READY;
    }else if(c.final&&!c.header_stop&&((c.overflow&&rc==CURLE_WRITE_ERROR)||
             rc==CURLE_PARTIAL_FILE||rc==CURLE_RECV_ERROR||rc==CURLE_OPERATION_TIMEDOUT||
             (c.expired&&rc==CURLE_ABORTED_BY_CALLBACK))){
        result=RSS_TRANSFER_FAILED; /* verified final peer, then ordinary read/limit error */
    }else if(!c.final&&!c.have_status&&!c.header_stop&&c.sockets==1U&&
             (rc==CURLE_COULDNT_CONNECT||rc==CURLE_OPERATION_TIMEDOUT)){
        result=RSS_TRANSFER_FAILED; /* exact public pinned attempt, no response */
    }
done:
    if(c.curl)curl_easy_cleanup(c.curl);
    curl_slist_free_all(resolved);free(c.body);
    return result;
}
bool vr_youtube_source_rss_execute_draft(vr_youtube_subscription_due *claim,
    const atomic_bool *cancel,vr_source_provider_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SOURCE_PROVIDER_HELD;
    /* Hard false, absent private owner, NO caller can expand authority. */
    if(!rss_authority()){vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube direct RSS transport is not qualified");return false;}
    const rss_transport_owner *owner=rss_owner();
    if(!owner||!owner->qualified_claim||!owner->transport.acquire||!owner->transport.resolve||
       !owner->transport.verify_owned||!owner->transport.release||!claim||!outcome||!e||
       (cancel&&atomic_load(cancel)))return false;
    vr_youtube_subscription_intent intent;vr_egress_target target={0};
    if(!vr_youtube_subscription_view(claim,&intent)||!rss_target(&intent,&target)||!owner->qualified_claim(claim,&intent))return false;
    const egress_transport_operator *op=&owner->transport;
    egress_transport_lease *lease=op->acquire(cancel);if(!lease)return false;
    bool applied=false;unsigned char *body=NULL;
    int64_t start=now_ms();if(start<0||start>INT64_MAX-20000)goto done;
    int64_t deadline=start+20000;
    egress_owned_answers answers={0};struct sockaddr_storage pin={0};vr_egress_rejection rejection={0};
    if(!op->resolve(lease,&target,0,deadline,cancel,&answers)||!op->verify_owned(lease,&answers)||
       answers.hop!=0||memcmp(answers.target.host,target.host,sizeof(target.host))||answers.target.port!=target.port||
       memcmp(answers.target.canonical_url,target.canonical_url,sizeof(target.canonical_url))||
       !answers.target.https||answers.target.literal||!answers.count||answers.count>VR_EGRESS_ADDRESS_LIMIT||
       !vr_egress_validate_answers(&target,answers.addresses,answers.count,&pin,&rejection)||
       (cancel&&atomic_load(cancel)))goto done;
    vr_source_provider_delivery delivery={.kind=VR_SOURCE_PROVIDER_RSS};
    rss_wire_outcome wire=rss_exchange(&target,&pin,deadline,cancel,&delivery,&body);
    if(wire==RSS_HELD||(cancel&&atomic_load(cancel)))goto done;
    /* Socket is already destroyed; keep the transferred bounded body and
     * owner lease through B136, then free/release. Qualified ordinary
     * transfer error maps through B136 as failure;
     * all unsafe/unknown transport facts retain the current phase. */
    applied=vr_youtube_subscription_provider_event(claim,VR_SUB_RSS,&delivery,cancel,outcome,e);
done:
    free(body);op->release(lease);
    if(!applied&&*outcome==VR_SOURCE_PROVIDER_HELD)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube direct RSS transport held");
    return applied;
}
