#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_fetch_lifecycle.h"
#include "videoroll/youtube_rss_transport.h"
#include "videoroll/youtube_home_transport.h"
#include "videoroll/youtube_home_run.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <openssl/evp.h>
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
    size_t header_bytes,used,body_capacity;
    unsigned char *body;
    uint64_t content_length;
    bool have_status,final,header_stop,overflow,unsafe,expired,have_length,have_chunked,cap_at_header;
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
        if(c->cap_at_header&&c->have_length&&c->content_length>c->body_capacity){c->overflow=true;return 0;}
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
    if(n>c->body_capacity-c->used){c->overflow=true;return 0;}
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
    rss_connection c={.target=*target,.pin=*pin,.deadline=deadline,.cancel=cancel,.fd=CURL_SOCKET_BAD,.body_capacity=RSS_BODY_MAX};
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

/* B160 Home direct transport. Same exact B153 pinned H1/frame/peer
 * primitives, separate absent private authority for claim+cookie owner.
 * Do not reuse /fetch auth or RSS owner. No live credential accessor. */
#define HOME_WIRE_MAX 12000000U
#define HOME_COOKIE_MAX 8192U
#define HOME_FIELD_MAX 256U
static const char home_origin[]="https://www.youtube.com";
static const char home_ua[]="Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/125.0.0.0 Safari/537.36";
static const char home_public_key[]="AIzaSyAO_FJ2SlqU8Q4STEHLGCilw_Y9_11qcW8";
typedef struct {
    char cookie[HOME_COOKIE_MAX+1U],timezone[129];
    size_t cookie_length;
} home_private_credentials;
typedef struct {
    bool (*qualified_claim)(const vr_youtube_home_due *);
    egress_transport_operator transport;
    /* Future owned normalized Cookie header (original validated
     * youtube_settings + cookie_header), direct/no proxy settings, synthetic
     * marker-only lease. Owner verifies exact claim and cleans independently.
     * No real file, settings/environment or credential read implemented. */
    bool (*synthetic_credentials)(egress_transport_lease *,const vr_youtube_home_due *,home_private_credentials *);
} home_transport_owner;
static bool home_transport_authority(void){return false;}
static const home_transport_owner *home_transport_operator(void){return NULL;}
typedef struct {
    char visitor[HOME_FIELD_MAX+1U],sid[HOME_FIELD_MAX+1U];
} home_cookie_projection;
typedef struct {
    char key[129],visitor[HOME_FIELD_MAX+1U],version[HOME_FIELD_MAX+1U],
         os[HOME_FIELD_MAX+1U],os_version[HOME_FIELD_MAX+1U],browser[HOME_FIELD_MAX+1U],
         browser_version[HOME_FIELD_MAX+1U],make[HOME_FIELD_MAX+1U],model[HOME_FIELD_MAX+1U],timezone[HOME_FIELD_MAX+1U];
} home_session_projection;
typedef enum {HOME_WIRE_HELD=0,HOME_WIRE_FAILED,HOME_WIRE_BOUND,HOME_WIRE_READY} home_wire_outcome;
typedef struct {
    unsigned status;
    unsigned char *body;
    size_t length;
    bool known_length;
    uint64_t content_length;
} home_wire_response;
static void home_response_clear(home_wire_response *r){
    if(r->body){vr_crypto_clear(r->body,r->length);free(r->body);}
    *r=(home_wire_response){0};
}
static bool home_ascii_word(const char *p,size_t n,bool space){
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)p[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||
             c=='.'||(space&&(c==' '||c=='/'||c==':'||c=='+'||c=='('||c==')'))))return false;
    }
    return true;
}
static bool home_marker(const char *p,size_t n,const char *prefix){
    size_t k=strlen(prefix);return n>k&&n<=HOME_FIELD_MAX&&!memcmp(p,prefix,k)&&home_ascii_word(p,n,false);
}
static bool home_copy(char *out,size_t cap,const char *p,size_t n){
    if(n>=cap||memchr(p,0,n))return false;
    memcpy(out,p,n);out[n]=0;return true;
}
static bool home_credentials_project(const home_private_credentials *raw,home_cookie_projection *out){
    /* Exact normalized syntax (first name wins already resolved by private
     * original validator); marker values only, no actual cookie ever. */
    if(!raw->cookie_length||raw->cookie_length>HOME_COOKIE_MAX||
       strnlen(raw->cookie,sizeof(raw->cookie))!=raw->cookie_length)return false;
    size_t tz=strnlen(raw->timezone,sizeof(raw->timezone));
    if(!tz||tz>=sizeof(raw->timezone)||!home_ascii_word(raw->timezone,tz,true)||memchr(raw->timezone,' ',tz))return false;
    typedef struct {const char *name;size_t length;} name_ref;
    name_ref seen[64];size_t count=0,pos=0;unsigned sid_rank=4U;
    strcpy(out->visitor,"visitor");out->sid[0]=0;
    while(pos<raw->cookie_length){
        size_t start=pos;
        while(pos<raw->cookie_length&&raw->cookie[pos]!='='&&raw->cookie[pos]!=';')++pos;
        size_t name_n=pos-start;
        if(!name_n||name_n>64U||count>=64U||pos>=raw->cookie_length||raw->cookie[pos]!='='||
           !home_ascii_word(raw->cookie+start,name_n,false))return false;
        for(size_t i=0;i<count;i++)if(seen[i].length==name_n&&!memcmp(seen[i].name,raw->cookie+start,name_n))return false;
        seen[count++]=(name_ref){raw->cookie+start,name_n};
        size_t val=++pos;while(pos<raw->cookie_length&&raw->cookie[pos]!=';')++pos;
        size_t val_n=pos-val;
        if(!home_marker(raw->cookie+val,val_n,"fixture-cookie-"))return false;
        const char *name=raw->cookie+start;
        if(name_n==18U&&!memcmp(name,"VISITOR_INFO1_LIVE",18U)){
            if(!home_copy(out->visitor,sizeof(out->visitor),raw->cookie+val,val_n))return false;
        }
        static const char *const sid_names[]={"SAPISID","__Secure-3PAPISID","APISID"};
        for(unsigned i=0;i<3U;i++){
            if(name_n==strlen(sid_names[i])&&!memcmp(name,sid_names[i],name_n)&&i<sid_rank){
                if(!home_copy(out->sid,sizeof(out->sid),raw->cookie+val,val_n))return false;
                sid_rank=i;
            }
        }
        if(pos<raw->cookie_length){
            if(pos+2U>=raw->cookie_length||raw->cookie[pos+1U]!=' ')return false;
            pos+=2U;
        }
    }
    return count>0;
}
static bool home_session_field(char *out,size_t cap,yyjson_val *v,const char *fallback){
    const char *value=fallback;size_t n=strlen(fallback);
    if(yyjson_is_str(v)&&yyjson_get_len(v)){value=yyjson_get_str(v);n=yyjson_get_len(v);}
    /* Bounded ASCII JSON/header-safe subset. Unknown escape/Unicode
     * values held rather than truncating or silently using a default. */
    return home_ascii_word(value,n,true)&&home_copy(out,cap,value,n);
}
/* Check all decoded bootstrap values even if the session projection ignores
 * them, including old duplicate map values. Do not use yyjson's broader
 * depth envelope to fabricate a Rust serde success. */
static bool home_session_tree(yyjson_val *v,unsigned depth,size_t *nodes){
    if(!v||depth>127U||*nodes>=200000U)return false;
    ++*nodes;
    if(yyjson_is_obj(v)){
        if(depth>=127U||yyjson_obj_size(v)>1024U)return false;
        yyjson_obj_iter iter=yyjson_obj_iter_with(v);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&iter))!=NULL)
            if(!home_session_tree(yyjson_obj_iter_get_val(key),depth+1U,nodes))return false;
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_arr_iter iter=yyjson_arr_iter_with(v);yyjson_val *child;
        while((child=yyjson_arr_iter_next(&iter))!=NULL)
            if(!home_session_tree(child,depth+1U,nodes))return false;
    }
    return true;
}
static bool home_session_decode(const home_wire_response *sw,const home_private_credentials *credentials,
    const home_cookie_projection *cookie,home_session_projection *s){
    yyjson_doc *doc=NULL;yyjson_val *config=NULL,*device=NULL;
    if(sw->status>=200U&&sw->status<300U&&sw->length>=4U&&!memcmp(sw->body,")]}'",4U)){
        yyjson_read_err err={0};doc=yyjson_read_opts((char*)(void*)(sw->body+4U),sw->length-4U,0,NULL,&err);
        if(!doc&&(err.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION||err.code==YYJSON_READ_ERROR_INVALID_NUMBER||
                  err.code==YYJSON_READ_ERROR_DEPTH||err.code==YYJSON_READ_ERROR_INVALID_STRING))return false;
        if(doc){
            yyjson_val *root=yyjson_doc_get_root(doc);size_t nodes=0;
            if(!home_session_tree(root,0U,&nodes)){yyjson_doc_free(doc);return false;}
            config=yyjson_arr_get(yyjson_arr_get(root,0U),2U);
            device=yyjson_arr_get(yyjson_arr_get(config,0U),0U);
        }
    }
    bool ok=home_session_field(s->key,sizeof(s->key),yyjson_arr_get(config,1U),home_public_key)&&
        (!strcmp(s->key,home_public_key)||home_marker(s->key,strlen(s->key),"fixture-key-"));
#define HOME_PICK(field,index,fallback) if(ok)ok=home_session_field(s->field,sizeof(s->field),yyjson_arr_get(device,index),fallback)
    HOME_PICK(visitor,13U,cookie->visitor);
    HOME_PICK(version,16U,"2.20260206.01.00");
    HOME_PICK(os,17U,"Windows");
    HOME_PICK(os_version,18U,"10.0");
    HOME_PICK(browser,86U,"Chrome");
    HOME_PICK(browser_version,87U,"125.0.0.0");
    HOME_PICK(make,11U,"");
    HOME_PICK(model,12U,"");
    HOME_PICK(timezone,79U,credentials->timezone);
#undef HOME_PICK
    if(ok&&strcmp(s->visitor,"visitor")&&!home_marker(s->visitor,strlen(s->visitor),"fixture-cookie-")&&
       !home_marker(s->visitor,strlen(s->visitor),"fixture-visitor-"))ok=false;
    yyjson_doc_free(doc);return ok;
}
static bool home_auth_header(const home_cookie_projection *cookie,char out[128]){
    out[0]=0;if(!cookie->sid[0])return true;
    time_t now=time(NULL);if(now<0)return false;
    char source[512];unsigned char hash[EVP_MAX_MD_SIZE];unsigned n=0;
    int len=snprintf(source,sizeof(source),"%llu %s %s",(unsigned long long)now,cookie->sid,home_origin);
    bool ok=len>0&&(size_t)len<sizeof(source)&&EVP_Digest(source,(size_t)len,hash,&n,EVP_sha1(),NULL)==1&&n==20U;
    vr_crypto_clear(source,sizeof(source));
    if(ok){
        int prefix=snprintf(out,128U,"SAPISIDHASH %llu_",(unsigned long long)now);
        if(prefix<0||(size_t)prefix+40U>=128U)ok=false;
        else for(size_t i=0;i<20U;i++)(void)snprintf(out+(size_t)prefix+i*2U,3U,"%02x",hash[i]);
    }
    vr_crypto_clear(hash,sizeof(hash));return ok;
}
static bool home_request_json(const home_session_projection *s,const vr_youtube_home_browse_intent *intent,
    char out[8192],size_t *length){
    if(intent->page>3U||(intent->page==0U&&intent->synthetic_continuation)||
       (intent->page>0U&&(!intent->synthetic_continuation||intent->continuation_length!=strlen(intent->synthetic_continuation)||
        !home_marker(intent->synthetic_continuation,intent->continuation_length,"fixture-cont-"))))return false;
    /* All interpolated values were restricted to JSON quote/backslash-free
     * ASCII in home_session_field/marker; exact original context keys. */
    int n=snprintf(out,8192U,
        "{\"context\":{\"client\":{\"hl\":\"en\",\"gl\":\"US\",\"clientName\":\"WEB\","
        "\"clientVersion\":\"%s\",\"visitorData\":\"%s\",\"userAgent\":\"%s\",\"osName\":\"%s\","
        "\"osVersion\":\"%s\",\"browserName\":\"%s\",\"browserVersion\":\"%s\",\"deviceMake\":\"%s\",\"deviceModel\":\"%s\","
        "\"timeZone\":\"%s\",\"remoteHost\":\"\",\"screenDensityFloat\":1,\"screenHeightPoints\":1440,\"screenPixelDensity\":1,"
        "\"screenWidthPoints\":2560,\"platform\":\"DESKTOP\",\"clientFormFactor\":\"UNKNOWN_FORM_FACTOR\","
        "\"userInterfaceTheme\":\"USER_INTERFACE_THEME_LIGHT\",\"utcOffsetMinutes\":0,\"memoryTotalKbytes\":\"8000000\","
        "\"originalUrl\":\"https://www.youtube.com/\",\"mainAppWebInfo\":{\"graftUrl\":\"https://www.youtube.com/\","
        "\"pwaInstallabilityStatus\":\"PWA_INSTALLABILITY_STATUS_UNKNOWN\",\"webDisplayMode\":\"WEB_DISPLAY_MODE_BROWSER\","
        "\"isWebNativeShareAvailable\":true}},\"user\":{\"enableSafetyMode\":false,\"lockedSafetyMode\":false},"
        "\"request\":{\"useSsl\":true,\"internalExperimentFlags\":[]}},\"%s\":\"%s\"}",
        s->version,s->visitor,home_ua,s->os,s->os_version,s->browser,s->browser_version,s->make,s->model,s->timezone,
        intent->page?"continuation":"browseId",intent->page?intent->synthetic_continuation:"FEwhat_to_watch");
    if(n<0||(size_t)n>=8192U)return false;
    *length=(size_t)n;return true;
}
static bool home_header(struct curl_slist **list,const char *name,const char *value){
    char line[HOME_COOKIE_MAX+256U];size_t n=strlen(value);
    if(n>HOME_COOKIE_MAX||strpbrk(value,"\r\n"))return false;
    int len=snprintf(line,sizeof(line),"%s: %s",name,value);
    bool ok=len>=0&&(size_t)len<sizeof(line);
    if(ok){struct curl_slist *next=curl_slist_append(*list,line);ok=next!=NULL;if(next)*list=next;}
    vr_crypto_clear(line,sizeof(line));return ok;
}
static void home_headers_clear(struct curl_slist *list){
    for(struct curl_slist *node=list;node;node=node->next)if(node->data)vr_crypto_clear(node->data,strlen(node->data));
    curl_slist_free_all(list);
}
static bool home_sw_headers(const home_private_credentials *credentials,const home_cookie_projection *cookie,struct curl_slist **headers){
    char timezone[129],line[512];size_t n=strlen(credentials->timezone);
    memcpy(timezone,credentials->timezone,n+1U);for(size_t i=0;i<n;i++)if(timezone[i]=='/')timezone[i]='.';
    int len=snprintf(line,sizeof(line),"PREF=tz=%s;VISITOR_INFO1_LIVE=%s;",timezone,cookie->visitor);
    bool ok=len>0&&(size_t)len<sizeof(line)&&home_header(headers,"Referer","https://www.youtube.com/sw.js")&&home_header(headers,"Cookie",line);
    vr_crypto_clear(line,sizeof(line));vr_crypto_clear(timezone,sizeof(timezone));return ok;
}
static bool home_browse_headers(const home_private_credentials *credentials,const home_cookie_projection *cookie,
    const home_session_projection *session,struct curl_slist **headers){
    char auth[128];bool ok=home_auth_header(cookie,auth)&&
        home_header(headers,"Origin",home_origin)&&home_header(headers,"Referer","https://www.youtube.com/")&&
        home_header(headers,"Cookie",credentials->cookie)&&home_header(headers,"X-YouTube-Client-Name","1")&&
        home_header(headers,"X-YouTube-Client-Version",session->version)&&home_header(headers,"X-Goog-Visitor-Id",session->visitor)&&
        home_header(headers,"Content-Type","application/json");
    if(ok&&auth[0])ok=home_header(headers,"Authorization",auth)&&home_header(headers,"X-Goog-Authuser","0");
    vr_crypto_clear(auth,sizeof(auth));return ok;
}
static bool home_target(bool browse,const home_session_projection *session,vr_egress_target *target){
    char url[512];int n;
    if(browse){
        if(!session||(!home_marker(session->key,strlen(session->key),"fixture-key-")&&strcmp(session->key,home_public_key)))return false;
        n=snprintf(url,sizeof(url),"https://www.youtube.com/youtubei/v1/browse?key=%s&prettyPrint=false",session->key);
    }else n=snprintf(url,sizeof(url),"https://www.youtube.com/sw.js_data");
    vr_egress_rejection reject={0};
    return n>0&&(size_t)n<sizeof(url)&&vr_egress_target_candidate(url,(size_t)n,target,&reject)&&target->https&&!target->literal&&
        target->port==443&&!strcmp(target->host,"www.youtube.com")&&!strcmp(target->canonical_url,url);
}
static home_wire_outcome home_exchange(const egress_transport_operator *op,egress_transport_lease *lease,
    const vr_egress_target *target,unsigned hop,bool browse,struct curl_slist *headers,const char *body,size_t length,
    const atomic_bool *cancel,home_wire_response *out){
    int64_t start=now_ms();if(start<0||start>INT64_MAX-20000)return HOME_WIRE_HELD;
    int64_t deadline=start+20000;
    egress_owned_answers answers={0};struct sockaddr_storage pin={0};vr_egress_rejection reject={0};
    if(!op->resolve(lease,target,hop,deadline,cancel,&answers)||!op->verify_owned(lease,&answers)||
       answers.hop!=hop||memcmp(answers.target.host,target->host,sizeof(target->host))||answers.target.port!=target->port||
       memcmp(answers.target.canonical_url,target->canonical_url,sizeof(target->canonical_url))||
       !answers.target.https||answers.target.literal||!answers.count||answers.count>VR_EGRESS_ADDRESS_LIMIT||
       !vr_egress_validate_answers(target,answers.addresses,answers.count,&pin,&reject)||
       (cancel&&atomic_load(cancel)))return HOME_WIRE_HELD;
    rss_connection c={.target=*target,.pin=pin,.deadline=deadline,.cancel=cancel,.fd=CURL_SOCKET_BAD,
        .body_capacity=HOME_WIRE_MAX,.cap_at_header=true};
    struct curl_slist *resolved=NULL;home_wire_outcome result=HOME_WIRE_HELD;
    if(!rss_active(&c))return c.expired?HOME_WIRE_FAILED:HOME_WIRE_HELD;
    c.body=malloc(HOME_WIRE_MAX);if(!c.body)goto done;
    c.curl=curl_easy_init();if(!c.curl||!fixed_resolve_list(target,&pin,&resolved))goto done;
    int64_t now=now_ms();if(now<0||now>=deadline||deadline-now>20000)goto done;
    long remaining=(long)(deadline-now);
#define HOME_OPT(k,v) do{if(curl_easy_setopt(c.curl,k,v)!=CURLE_OK)goto done;}while(0)
    HOME_OPT(CURLOPT_URL,target->canonical_url);
    if(browse){
        if(!body||!length||length>=8192U)goto done;
        HOME_OPT(CURLOPT_POST,1L);HOME_OPT(CURLOPT_POSTFIELDS,body);HOME_OPT(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)length);
    }else HOME_OPT(CURLOPT_HTTPGET,1L);
    HOME_OPT(CURLOPT_PROTOCOLS_STR,"https");HOME_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    HOME_OPT(CURLOPT_FOLLOWLOCATION,0L);HOME_OPT(CURLOPT_PROXY,"");HOME_OPT(CURLOPT_NOPROXY,"*");
    HOME_OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);HOME_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);
    HOME_OPT(CURLOPT_HTTPAUTH,(long)CURLAUTH_NONE);HOME_OPT(CURLOPT_PROXYAUTH,(long)CURLAUTH_NONE);
    HOME_OPT(CURLOPT_SSL_VERIFYPEER,1L);HOME_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    HOME_OPT(CURLOPT_FRESH_CONNECT,1L);HOME_OPT(CURLOPT_FORBID_REUSE,1L);
    HOME_OPT(CURLOPT_RESOLVE,resolved);HOME_OPT(CURLOPT_OPENSOCKETFUNCTION,rss_socket);HOME_OPT(CURLOPT_OPENSOCKETDATA,&c);
    HOME_OPT(CURLOPT_USERAGENT,home_ua);HOME_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    HOME_OPT(CURLOPT_PATH_AS_IS,1L);HOME_OPT(CURLOPT_HTTP_CONTENT_DECODING,0L);
    HOME_OPT(CURLOPT_HTTPHEADER,headers);HOME_OPT(CURLOPT_VERBOSE,0L);
    HOME_OPT(CURLOPT_NOSIGNAL,1L);HOME_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining);HOME_OPT(CURLOPT_TIMEOUT_MS,remaining);
    HOME_OPT(CURLOPT_HEADERFUNCTION,rss_header);HOME_OPT(CURLOPT_HEADERDATA,&c);
    HOME_OPT(CURLOPT_WRITEFUNCTION,rss_body);HOME_OPT(CURLOPT_WRITEDATA,&c);
    HOME_OPT(CURLOPT_NOPROGRESS,0L);HOME_OPT(CURLOPT_XFERINFOFUNCTION,rss_progress);HOME_OPT(CURLOPT_XFERINFODATA,&c);
#undef HOME_OPT
    if(!rss_active(&c))goto done;
    CURLcode rc=curl_easy_perform(c.curl);
    if(c.unsafe||(cancel&&atomic_load(cancel)))goto done;
    int64_t completed=now_ms();if(completed<0)goto done;if(completed>=deadline)c.expired=true;
    if(c.final&&c.header_stop&&!c.overflow&&!c.expired&&rc==CURLE_WRITE_ERROR){
        out->status=c.status;result=HOME_WIRE_READY;
    }else if(c.final&&!c.header_stop&&c.overflow&&rc==CURLE_WRITE_ERROR)result=HOME_WIRE_BOUND;
    else if(c.final&&!c.header_stop&&!c.overflow&&!c.expired&&rc==CURLE_OK){
        if(c.have_length&&c.content_length!=(uint64_t)c.used)goto done;
        out->status=c.status;out->body=c.body;out->length=c.used;out->known_length=c.have_length;out->content_length=c.content_length;
        c.body=NULL;result=HOME_WIRE_READY;
    }else if(c.final&&!c.header_stop&&(rc==CURLE_PARTIAL_FILE||rc==CURLE_RECV_ERROR||rc==CURLE_OPERATION_TIMEDOUT||
             (c.expired&&rc==CURLE_ABORTED_BY_CALLBACK)))result=HOME_WIRE_FAILED;
    else if(!c.final&&!c.have_status&&!c.header_stop&&c.sockets==1U&&
            (rc==CURLE_COULDNT_CONNECT||rc==CURLE_OPERATION_TIMEDOUT))result=HOME_WIRE_FAILED;
done:
    if(c.curl)curl_easy_cleanup(c.curl);
    curl_slist_free_all(resolved);
    if(c.body){vr_crypto_clear(c.body,c.used);free(c.body);}
    return result;
}
bool vr_youtube_home_transport_execute_draft(vr_youtube_home_due *claim,const atomic_bool *cancel,
    vr_youtube_home_browse_state *outcome,char **json,size_t *length,vr_error *e){
    if(outcome)*outcome=VR_HOME_BROWSE_HELD;
    if(!home_transport_authority()){vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube Home transport not qualified");return false;}
    const home_transport_owner *owner=home_transport_operator();
    if(!owner||!owner->qualified_claim||!owner->synthetic_credentials||!owner->transport.acquire||
       !owner->transport.resolve||!owner->transport.verify_owned||!owner->transport.release||!claim||!outcome||
       !json||*json||!length||!e||(cancel&&atomic_load(cancel))||!owner->qualified_claim(claim))return false;
    const egress_transport_operator *op=&owner->transport;
    egress_transport_lease *lease=op->acquire(cancel);if(!lease)return false;
    home_private_credentials credentials={0};home_cookie_projection cookie={0};home_session_projection session={0};
    vr_youtube_home_browse *browse=NULL;home_wire_response response={0};
    struct curl_slist *headers=NULL;char body[8192]={0};size_t body_length=0;
    vr_egress_target target={0};bool applied=false;
    vr_youtube_home_browse_gate gate={.independently_reviewed_synthetic_pages=true};
    if(!vr_youtube_home_browse_begin(claim,&gate,&browse,e)||
       !owner->synthetic_credentials(lease,claim,&credentials)||!home_credentials_project(&credentials,&cookie)||
       !home_target(false,NULL,&target)||
       !home_sw_headers(&credentials,&cookie,&headers))goto done;
    home_wire_outcome wire=home_exchange(op,lease,&target,0U,false,headers,NULL,0,cancel,&response);
    home_headers_clear(headers);headers=NULL;
    if(wire==HOME_WIRE_HELD||wire==HOME_WIRE_BOUND||(cancel&&atomic_load(cancel)))goto done;
    /* Original SW failure/non-success falls back to an empty session;
     * unsafe/bounded ambiguity never becomes fabricated success. */
    if(wire==HOME_WIRE_FAILED)home_response_clear(&response);
    if(!home_session_decode(&response,&credentials,&cookie,&session))goto done;
    home_response_clear(&response);
    while(vr_youtube_home_browse_get_state(browse)==VR_HOME_BROWSE_NEEDS_PAGE){
        if(cancel&&atomic_load(cancel))goto done;
        vr_youtube_home_browse_intent intent;
        if(!vr_youtube_home_browse_next(browse,&intent)||!home_target(true,&session,&target)||
           !home_request_json(&session,&intent,body,&body_length)||!home_browse_headers(&credentials,&cookie,&session,&headers))goto done;
        wire=home_exchange(op,lease,&target,intent.page+1U,true,headers,body,body_length,cancel,&response);
        home_headers_clear(headers);headers=NULL;vr_crypto_clear(body,sizeof(body));body_length=0;
        if(wire==HOME_WIRE_HELD||(cancel&&atomic_load(cancel)))goto done;
        vr_youtube_home_browse_page page={.page=intent.page,.synthetic_continuation=intent.synthetic_continuation,
            .continuation_length=intent.continuation_length};
        if(wire==HOME_WIRE_READY){
            page.complete_delivery=true;page.http_status=response.status;page.body=response.body;page.body_length=response.length;
            page.content_length_known=response.known_length;page.content_length=response.content_length;
        }
        /* Exact ordinary failure or proven browse bound => typed incomplete
         * delivery. SW bound held above; original SW text was unbounded. */
        vr_youtube_home_browse_state state=vr_youtube_home_browse_accept(browse,&page,cancel,e);
        home_response_clear(&response);
        if(state==VR_HOME_BROWSE_HELD)goto done;
    }
    applied=vr_youtube_home_browse_apply(&browse,claim,cancel,outcome,json,length,e);
done:
    home_headers_clear(headers);home_response_clear(&response);vr_youtube_home_browse_free(browse);
    vr_crypto_clear(&credentials,sizeof(credentials));vr_crypto_clear(&cookie,sizeof(cookie));vr_crypto_clear(&session,sizeof(session));
    vr_crypto_clear(body,sizeof(body));vr_crypto_clear(&target,sizeof(target));op->release(lease);
    if(!applied&&*outcome==VR_HOME_BROWSE_HELD)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube Home transport held");
    return applied;
}

/* B170: exact single Home due/manual run context owner, source-only.
 * Same optional TU as B160, not linked into the production route/worker. */
struct vr_youtube_home_run {
    vr_youtube_home_due *claim;
    vr_youtube_home_browse *browse;
    vr_youtube_home_run_state state;
    vr_youtube_home_run_summary summary;
    uint64_t heartbeat_interval;
    int64_t heartbeat_at,last_clock;
};
static bool home_run_enabled(void){
#if defined(VR_YOUTUBE_HOME_RUN_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_RUN_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY == 1
    return true;
#else
    return false;
#endif
}
static bool home_run_gate_ok(const vr_youtube_home_run_gate *g,vr_youtube_home_run_context context){
    if(!home_run_enabled()||!g||!g->independently_reviewed_owned_run||!g->due_gate.owned_database_validated||
       !g->due_gate.isolated_synthetic_feed)return false;
    switch(context){
    case VR_HOME_RUN_WORKER_DUE:return g->worker_fixture_context;
    case VR_HOME_RUN_CLI_DUE:return g->cli_fixture_context;
    case VR_HOME_RUN_MANUAL_FORCE:return g->authenticated_manual_fixture;
    default:return false;
    }
}
static bool home_run_active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static vr_youtube_home_run_state home_run_stop(vr_youtube_home_run *r,vr_youtube_home_run_state state,vr_error *e,const char *detail){
    if(r)r->state=state;
    if(detail)vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",detail);
    return state;
}
void vr_youtube_home_run_free(vr_youtube_home_run *r){
    if(!r)return;
    vr_youtube_home_browse_free(r->browse);vr_youtube_home_due_free(r->claim);free(r);
}
static bool home_run_next_heartbeat(vr_youtube_home_run *r){
    int64_t now=now_ms();if(now<0||now<r->last_clock||now>INT64_MAX-(int64_t)r->heartbeat_interval*1000)return false;
    r->last_clock=now;r->heartbeat_at=now+(int64_t)r->heartbeat_interval*1000;return true;
}
vr_youtube_home_run_state vr_youtube_home_run_begin(vr_db_pool *db,const vr_youtube_home_run_gate *gate,
    vr_youtube_home_run_context context,int64_t configured_ttl,const atomic_bool *cancel,vr_youtube_home_run **out,vr_error *e){
    if(!home_run_gate_ok(gate,context)||!db||!out||*out||!e||!home_run_active(cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic Home run gate held");return VR_HOME_RUN_HELD;
    }
    vr_youtube_home_run *r=calloc(1,sizeof(*r));if(!r){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"Home run owner allocation failed");return VR_HOME_RUN_ERROR;}
    r->summary.context=context;r->summary.worker_tick_seconds=context==VR_HOME_RUN_WORKER_DUE?60U:0U;
    int64_t ttl=configured_ttl<30?30:configured_ttl>3600?3600:configured_ttl;
    r->heartbeat_interval=(uint64_t)ttl/3U;
    if(r->heartbeat_interval<5U)r->heartbeat_interval=5U;
    if(r->heartbeat_interval>60U)r->heartbeat_interval=60U;
    vr_youtube_home_due_options options;
    vr_youtube_home_due_result result=context==VR_HOME_RUN_MANUAL_FORCE?
        vr_youtube_home_force_claim(db,&gate->due_gate,gate->authenticated_manual_fixture,ttl,cancel,&r->claim,&options,e):
        vr_youtube_home_due_claim(db,&gate->due_gate,ttl,cancel,&r->claim,&options,e);
    *out=r;
    if(result==VR_HOME_DUE_CONFLICT)return home_run_stop(r,VR_HOME_RUN_CONFLICT,e,NULL);
    if(result==VR_HOME_DUE_SKIPPED){
        if(context==VR_HOME_RUN_MANUAL_FORCE){
            vr_error_set(e,VR_ERROR_CONFLICT,"conflict: YouTube home scan did not run");
            return home_run_stop(r,VR_HOME_RUN_CONFLICT,e,NULL);
        }
        vr_error_clear(e);return home_run_stop(r,VR_HOME_RUN_SKIPPED,e,NULL);
    }
    if(result!=VR_HOME_DUE_CLAIMED||!r->claim)
        return home_run_stop(r,result==VR_HOME_DUE_HELD?VR_HOME_RUN_HELD:VR_HOME_RUN_ERROR,e,NULL);
    vr_youtube_home_browse_gate bg={.independently_reviewed_synthetic_pages=true};
    if(!home_run_active(cancel)||!home_run_next_heartbeat(r)||!vr_youtube_home_browse_begin(r->claim,&bg,&r->browse,e))
        return home_run_stop(r,VR_HOME_RUN_HELD,e,"synthetic Home claim continuation held");
    return home_run_stop(r,VR_HOME_RUN_NEEDS_PAGE,e,NULL);
}
vr_youtube_home_run_state vr_youtube_home_run_get_state(const vr_youtube_home_run *r){
    return home_run_enabled()&&r?r->state:VR_HOME_RUN_HELD;
}
bool vr_youtube_home_run_summary_read(const vr_youtube_home_run *r,vr_youtube_home_run_summary *out){
    if(!home_run_enabled()||!r||!out)return false;
    *out=r->summary;return true;
}
bool vr_youtube_home_run_view(const vr_youtube_home_run *r,vr_youtube_home_run_intent *out){
    if(!home_run_enabled()||!r||!out||!r->claim||!r->browse||r->state!=VR_HOME_RUN_NEEDS_PAGE)return false;
    *out=(vr_youtube_home_run_intent){.context=r->summary.context,.heartbeat_interval_seconds=r->heartbeat_interval};
    return vr_youtube_home_browse_next(r->browse,&out->page);
}
bool vr_youtube_home_run_heartbeat(vr_youtube_home_run *r,const atomic_bool *cancel,vr_error *e){
    if(!home_run_enabled()||!r||!e||!r->claim||(r->state!=VR_HOME_RUN_NEEDS_PAGE&&r->state!=VR_HOME_RUN_READY&&r->state!=VR_HOME_RUN_FEED_FAILED))return false;
    int64_t now=now_ms();
    if(!home_run_active(cancel)||now<0||now<r->last_clock){
        home_run_stop(r,VR_HOME_RUN_HELD,e,"synthetic Home heartbeat interrupted or clock held");return false;
    }
    r->last_clock=now;
    if(now<r->heartbeat_at)return true;
    if(!vr_youtube_home_due_renew(r->claim,cancel,e)||!home_run_next_heartbeat(r)||!home_run_active(cancel)){
        home_run_stop(r,VR_HOME_RUN_HELD,e,"synthetic Home lease lost or heartbeat uncertain");return false;
    }
    vr_error_clear(e);return true;
}
vr_youtube_home_run_state vr_youtube_home_run_accept(vr_youtube_home_run *r,const vr_youtube_home_browse_page *input,
    const atomic_bool *cancel,vr_error *e){
    if(!home_run_enabled()||!r||!r->browse||!e||r->state!=VR_HOME_RUN_NEEDS_PAGE)return VR_HOME_RUN_HELD;
    if(!vr_youtube_home_run_heartbeat(r,cancel,e))return VR_HOME_RUN_HELD;
    vr_youtube_home_browse_state state=vr_youtube_home_browse_accept(r->browse,input,cancel,e);
    if(state==VR_HOME_BROWSE_HELD)return home_run_stop(r,VR_HOME_RUN_HELD,e,NULL);
    /* B158 whole parse may take time; do not rely on the pre-page renewal.
     * No actual transport heartbeat worker exists in this draft. */
    if(!vr_youtube_home_run_heartbeat(r,cancel,e))return VR_HOME_RUN_HELD;
    if(state==VR_HOME_BROWSE_READY)return home_run_stop(r,VR_HOME_RUN_READY,e,NULL);
    if(state==VR_HOME_BROWSE_FAILED)return home_run_stop(r,VR_HOME_RUN_FEED_FAILED,e,NULL);
    if(state==VR_HOME_BROWSE_NEEDS_PAGE)return VR_HOME_RUN_NEEDS_PAGE;
    return home_run_stop(r,VR_HOME_RUN_HELD,e,"synthetic Home browse phase held");
}
static vr_youtube_home_run_state home_run_applied(vr_youtube_home_run *r,bool applied,vr_youtube_home_browse_state outcome,
    char **json,size_t *length,vr_error *e){
    if(applied&&outcome==VR_HOME_BROWSE_READY&&*json&&*length){
        r->summary.did_run=true;vr_error_clear(e);return home_run_stop(r,VR_HOME_RUN_COMPLETED,e,NULL);
    }
    if(applied&&outcome==VR_HOME_BROWSE_FAILED&&!*json&&!*length){
        /* A successful failure-history update is not a successful run;
         * original run_inner propagates its execute error after release. */
        r->summary.known_failure_recorded=true;
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube Home scan failed");
        return home_run_stop(r,VR_HOME_RUN_FAILED,e,NULL);
    }
    free(*json);*json=NULL;*length=0;
    if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"Home result or committed receipt uncertain");
    return home_run_stop(r,VR_HOME_RUN_HELD,e,NULL);
}
vr_youtube_home_run_state vr_youtube_home_run_finish(vr_youtube_home_run *r,const atomic_bool *cancel,
    char **json,size_t *length,vr_error *e){
    if(!home_run_enabled()||!r||!e||!json||*json||!length||!r->claim||!r->browse||
       (r->state!=VR_HOME_RUN_READY&&r->state!=VR_HOME_RUN_FEED_FAILED))return VR_HOME_RUN_HELD;
    *length=0;
    if(!vr_youtube_home_run_heartbeat(r,cancel,e))return VR_HOME_RUN_HELD;
    vr_youtube_home_browse_state outcome=VR_HOME_BROWSE_HELD;
    bool applied=vr_youtube_home_browse_apply(&r->browse,r->claim,cancel,&outcome,json,length,e);
    return home_run_applied(r,applied,outcome,json,length,e);
}
/* B160 private owner is absent; separate Home run transport authority
 * also hard false until old settings snapshot/heartbeat/credentials
 * independently qualified. No current process/timer/DB/transport invocation. */
static bool home_run_native_authority(void){return false;}
vr_youtube_home_run_state vr_youtube_home_run_native(vr_youtube_home_run *r,const atomic_bool *cancel,
    char **json,size_t *length,vr_error *e){
    if(!home_run_enabled()||!home_run_native_authority()){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native Home run transport held");return VR_HOME_RUN_HELD;
    }
    if(!r||!e||!json||*json||!length||!r->claim||!r->browse||r->state!=VR_HOME_RUN_NEEDS_PAGE)return VR_HOME_RUN_HELD;
    *length=0;vr_youtube_home_run_intent intent;
    if(!vr_youtube_home_run_view(r,&intent)||intent.page.page!=0U||!vr_youtube_home_run_heartbeat(r,cancel,e))
        return home_run_stop(r,VR_HOME_RUN_HELD,e,"native Home run phase held");
    /* B160 must own its sole initial B158 page sequence, never replace
     * an in-progress synthetic page owner or take another DB claim. */
    vr_youtube_home_browse_free(r->browse);r->browse=NULL;
    vr_youtube_home_browse_state outcome=VR_HOME_BROWSE_HELD;
    bool applied=vr_youtube_home_transport_execute_draft(r->claim,cancel,&outcome,json,length,e);
    return home_run_applied(r,applied,outcome,json,length,e);
}
