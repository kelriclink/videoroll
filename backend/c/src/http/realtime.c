#define _POSIX_C_SOURCE 200809L
#include "videoroll/realtime.h"
#include "videoroll/auth.h"
#include "videoroll/desktop_grants_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/management.h"
#include "videoroll/realtime_contract.h"
#include "videoroll/realtime_clock_contract.h"
#include "videoroll/realtime_login_read.h"
#include "videoroll/subtitle_queue.h"
#include <libpq-fe.h>
#include <openssl/evp.h>
#include <stdatomic.h>
#include <pthread.h>
#include <poll.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_MSG 8192U
#define RING_SIZE 512U
#define WS_LIMIT 64U
#define AUTH_LIMIT 16U
#define TX_COUNT 32U
#define TX_BYTES (4U*1024U*1024U)
#define TIMER_USEC 50000U
typedef struct {uint64_t seq;size_t len;char raw[MAX_MSG+1U];} notice;
typedef struct {uint64_t seq;char *json;} snapshot;
typedef struct {unsigned char *wire;size_t len;int64_t since;} out_frame;
struct vr_realtime {
    const vr_config *config;vr_db_pool *db;vr_resource_runtime *resources;
    pthread_mutex_t lock;pthread_t listener,poller[3];
    atomic_bool stop,force[3];atomic_uint connections,auth_inflight,interest[3];
    uint64_t seq;notice ring[RING_SIZE];snapshot samples[3];
};
struct vr_realtime_session {
    vr_realtime *rt;atomic_uint refs;atomic_int auth;char cookie[4096];
    bool opened,ready,binary,rx_active,rx_pending,pending[3];int64_t auth_deadline,drain_since,closing_since;
    unsigned closing_code;const char *closing_reason;
    uint64_t cursor,seen[3];vr_realtime_state state;vr_realtime_clock clock;
    vr_realtime_login_cache login;
    size_t received,tx_read,tx_n,tx_bytes;unsigned char rx[MAX_MSG+1U];
    out_frame tx[TX_COUNT];
};
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void pause_ms(long ms){struct timespec t={.tv_sec=ms/1000L,.tv_nsec=(ms%1000L)*1000000L};while(nanosleep(&t,&t)&&errno==EINTR){}}
static void uuid_text(const unsigned char v[16],char out[37]){
    static const char hex[]="0123456789abcdef";size_t p=0;
    for(size_t i=0;i<16U;i++){
        if(i==4U||i==6U||i==8U||i==10U)out[p++]='-';
        out[p++]=hex[v[i]>>4];out[p++]=hex[v[i]&15U];
    }
    out[p]='\0';
}
static bool uuid_new(char out[37]){
    unsigned char b[16];if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&15U)|64U);b[8]=(unsigned char)((b[8]&63U)|128U);uuid_text(b,out);return true;
}
static bool timestamp(char out[40]){
    struct timespec t;struct tm u;if(clock_gettime(CLOCK_REALTIME,&t)||!gmtime_r(&t.tv_sec,&u))return false;
    if(!strftime(out,24U,"%Y-%m-%dT%H:%M:%S",&u))return false;
    if(!t.tv_nsec){out[19]='Z';out[20]=0;return true;}
    int n=t.tv_nsec%1000000L==0?snprintf(out+19,21U,".%03ldZ",t.tv_nsec/1000000L):
        t.tv_nsec%1000L==0?snprintf(out+19,21U,".%06ldZ",t.tv_nsec/1000L):
        snprintf(out+19,21U,".%09ldZ",t.tv_nsec);
    return n>0&&n<21;
}
static int close_code(struct lws *wsi,vr_realtime_session *s,unsigned code,const char *reason){
    if(!s->closing_code){s->closing_code=code;s->closing_reason=reason;s->closing_since=now_ms();}
    lws_callback_on_writable(wsi);lws_set_timer_usecs(wsi,TIMER_USEC);return 0;
}
static bool header_copy(struct lws *wsi,enum lws_token_indexes name,char *out,size_t size){
    int n=lws_hdr_total_length(wsi,name);
    if(n<=0||(size_t)n>=size)return false;
    char extra[2];if(lws_hdr_copy_fragment(wsi,extra,sizeof(extra),name,1)>=0||lws_hdr_fragment_length(wsi,name,1)>0)return false;
    int got=lws_hdr_copy(wsi,out,(int)size,name);
    return got==n&&!memchr(out,0,(size_t)n);
}
static bool origin_allowed(struct lws *wsi){
    char origin[4096],host[4096];
    return header_copy(wsi,WSI_TOKEN_ORIGIN,origin,sizeof(origin))&&
        header_copy(wsi,WSI_TOKEN_HOST,host,sizeof(host))&&
        vr_realtime_origin_allowed(origin,strlen(origin),host,strlen(host));
}
static void publish_notice(vr_realtime *r,const char *p,size_t n){
    pthread_mutex_lock(&r->lock);notice *slot=&r->ring[++r->seq%RING_SIZE];
    slot->seq=r->seq;slot->len=n<=MAX_MSG?n:0U;if(slot->len)memcpy(slot->raw,p,n);slot->raw[slot->len]=0;
    pthread_mutex_unlock(&r->lock);
}
static bool pg_wait(vr_realtime *r,PGconn *c,short events,int64_t deadline){
    while(!atomic_load(&r->stop)&&now_ms()<deadline){
        struct pollfd fd={.fd=PQsocket(c),.events=events};if(fd.fd<0)return false;
        int k=poll(&fd,1,100);
        if(k>0)return (fd.revents&events)!=0&&!(fd.revents&(POLLERR|POLLHUP|POLLNVAL));
        if(k<0&&errno!=EINTR)return false;
    }return false;
}
static PGconn *listener_open(vr_realtime *r){
    const char *const keywords[]={"dbname","connect_timeout","application_name","client_encoding",NULL};
    const char *const values[]={r->config->database_url,"10","videoroll-c-realtime","UTF8",NULL};
    PGconn *c=PQconnectStartParams(keywords,values,1);if(!c)return NULL;
    int64_t deadline=now_ms()+10000;bool ok=false;
    if(PQstatus(c)==CONNECTION_BAD)goto done;
    while(!atomic_load(&r->stop)&&now_ms()<deadline){
        PostgresPollingStatusType p=PQconnectPoll(c);
        if(p==PGRES_POLLING_OK){ok=true;break;}
        if(p==PGRES_POLLING_ACTIVE)continue;
        if(p!=PGRES_POLLING_READING&&p!=PGRES_POLLING_WRITING)break;
        if(!pg_wait(r,c,p==PGRES_POLLING_READING?POLLIN:POLLOUT,deadline))break;
    }
    if(!ok||PQsetnonblocking(c,1)!=0||!PQsendQuery(c,"LISTEN videoroll_ui_commit_v1")){ok=false;goto done;}
    int k;while((k=PQflush(c))==1&&pg_wait(r,c,POLLOUT,deadline)){}
    if(k!=0){ok=false;goto done;}
    while(PQisBusy(c)&&pg_wait(r,c,POLLIN,deadline)&&PQconsumeInput(c)){}
    if(PQisBusy(c)){ok=false;goto done;}
    PGresult *res=PQgetResult(c);ok=res&&PQresultStatus(res)==PGRES_COMMAND_OK;PQclear(res);
    if((res=PQgetResult(c))!=NULL){PQclear(res);ok=false;}
done:
    if(!ok){PQfinish(c);return NULL;}return c;
}
static void *listen_main(void *arg){
    vr_realtime *r=arg;
    while(!atomic_load(&r->stop)){
        PGconn *c=listener_open(r);
        if(c){
            publish_notice(r,NULL,0);
            while(!atomic_load(&r->stop)){
                struct pollfd fd={.fd=PQsocket(c),.events=POLLIN};int k=poll(&fd,1,100);
                if(k<0){if(errno==EINTR)continue;break;}
                if(k>0&&((fd.revents&(POLLERR|POLLHUP|POLLNVAL))||!PQconsumeInput(c)))break;
                PGnotify *n;while((n=PQnotifies(c))){if(!strcmp(n->relname,"videoroll_ui_commit_v1"))publish_notice(r,n->extra,strlen(n->extra));PQfreemem(n);}
            }
            PQfinish(c);
        }
        for(unsigned i=0;i<10U&&!atomic_load(&r->stop);i++)pause_ms(100);
    }return NULL;
}
static const char *const interests[]={"queue","resources","publishing"};
typedef struct {vr_realtime *r;unsigned topic;} poller_arg;
static void *snap_main(void *arg){
    poller_arg in=*(poller_arg *)arg;free(arg);vr_realtime *r=in.r;unsigned i=in.topic;
    vr_error error;
    while(!atomic_load(&r->stop)){
        if(!atomic_load(&r->interest[i])||!atomic_exchange(&r->force[i],false)){pause_ms(50);continue;}
        char *json=NULL;size_t length=0;
        bool ok=i==0U?vr_subtitle_broker_snapshot(r->db,&json,&error):
            i==1U?vr_resource_runtime_read(r->resources,r->db,&r->stop,&json)==200:
            vr_realtime_login_read(r->db,&json,&length,&error)==200U;
        if(!ok||!json||strlen(json)>1024U*1024U){free(json);json=NULL;}
        pthread_mutex_lock(&r->lock);free(r->samples[i].json);r->samples[i].json=json;
        r->samples[i].seq++;pthread_mutex_unlock(&r->lock);
    }return NULL;
}
vr_realtime *vr_realtime_create(const vr_config *config,vr_db_pool *db,vr_resource_runtime *res){
    vr_error error;if(!vr_curl_runtime_init(&error))return NULL;
    vr_realtime *r=calloc(1,sizeof(*r));if(!r)return NULL;
    r->config=config;r->db=db;r->resources=res;atomic_init(&r->stop,false);atomic_init(&r->connections,0U);atomic_init(&r->auth_inflight,0U);
    for(unsigned i=0;i<3U;i++){atomic_init(&r->interest[i],0U);atomic_init(&r->force[i],false);}
    if(pthread_mutex_init(&r->lock,NULL)){free(r);return NULL;}
    if(pthread_create(&r->listener,NULL,listen_main,r)){pthread_mutex_destroy(&r->lock);free(r);return NULL;}
    unsigned n=0;
    for(;n<3U;n++){
        poller_arg *p=malloc(sizeof(*p));if(!p)break;*p=(poller_arg){r,n};
        if(pthread_create(&r->poller[n],NULL,snap_main,p)){free(p);break;}
    }
    if(n==3U)return r;
    atomic_store(&r->stop,true);pthread_join(r->listener,NULL);
    while(n)pthread_join(r->poller[--n],NULL);
    pthread_mutex_destroy(&r->lock);free(r);return NULL;
}
void vr_realtime_destroy(vr_realtime *r){
    if(!r)return;
    atomic_store(&r->stop,true);pthread_join(r->listener,NULL);
    for(unsigned i=0;i<3U;i++)pthread_join(r->poller[i],NULL);
    while(atomic_load(&r->auth_inflight))pause_ms(20);
    for(unsigned i=0;i<3U;i++)free(r->samples[i].json);
    pthread_mutex_destroy(&r->lock);free(r);
}
static void login_clear(vr_realtime_session *s){vr_realtime_login_clear(&s->login);}
static void release(vr_realtime_session *s){
    if(atomic_fetch_sub(&s->refs,1U)!=1U)return;
    for(size_t i=0;i<TX_COUNT;i++)free(s->tx[i].wire);
    login_clear(s);vr_crypto_clear(s->cookie,sizeof(s->cookie));free(s);
}
static bool auth_hash(vr_db_pool *db,char hash[512]){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,&e)||!vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT value_json->>'password_hash' FROM app_settings WHERE key='admin.auth'",0,NULL,&r,&e))goto done;
    size_t n=0;const char *value=vr_db_result_value(r,0,0,&n);
    if(value&&n<512U){memcpy(hash,value,n);hash[n]=0;ok=true;}
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* Match Rust first named cookie exactly; normalize the parsed i64 expiry
 * before signing, not the caller's lexical spelling. Feed only that
 * canonical cookie to the existing HMAC verifier. Never fall back to
 * a later named value after an empty or invalid first eligible value. */
static bool canonical_cookie(const char *raw,char out[4096]){
    const char *p=raw;
    for(const unsigned char *u=(const unsigned char *)raw;*u;u++)if((*u<32U&&*u!='\t')||*u>=127U)return false;
    while(*p){
        const char *end=strchr(p,';');if(!end)end=p+strlen(p);
        const char *a=p,*b=end;
        while(a<b&&(*a==' '||*a=='\t'))a++;
        while(b>a&&(b[-1]==' '||b[-1]=='\t'))b--;
        const char *eq=memchr(a,'=',(size_t)(b-a));
        if(eq&&(size_t)(eq-a)==22U&&!memcmp(a,"videoroll_admin_device",22U)&&b-eq-1<2048){
            a=eq+1;while(a<b&&(*a==' '||*a=='\t'))a++;
            const char *dot=memchr(a,'.',(size_t)(b-a));if(!dot||dot==a)return false;
            const char *dot2=memchr(dot+1,'.',(size_t)(b-dot-1));if(!dot2||dot2==dot+1||b-dot2-1!=43)return false;
            const char *n=dot+1;if(*n=='+'||*n=='-')n++;if(n==dot2)return false;
            for(;n<dot2;n++)if(*n<'0'||*n>'9')return false;
            for(n=dot2+1;n<b;n++)if(!((*n>='A'&&*n<='Z')||(*n>='a'&&*n<='z')||(*n>='0'&&*n<='9')||*n=='_'||*n=='-'))return false;
            /* 32 bytes encode to 43 unpadded base64url characters.
             * The last sextet carries only four significant bits. */
            static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            const char *tail=strchr(alphabet,b[-1]);
            if(!tail||((size_t)(tail-alphabet)&3U))return false;
            char *parsed=NULL;errno=0;long long expiry=strtoll(dot+1,&parsed,10);
            if(errno||parsed!=dot2)return false;
            int written=snprintf(out,4096,"videoroll_admin_device=%.*s.%lld.%.*s",(int)(dot-a),a,expiry,43,dot2+1);
            return written>0&&written<4096;
        }
        p=*end?end+1:end;
    }return false;
}
static bool unicode_nonblank(const char *value){
    size_t start=0,n=0;
    return value&&vr_management_trim_unicode_space(value,strlen(value),&start,&n)&&n>0U;
}
static void *auth_main(void *arg){
    vr_realtime_session *s=arg;vr_realtime *r=s->rt;char hash[512]={0},canonical[4096]={0};
    bool ok=!atomic_load(&r->stop)&&unicode_nonblank(r->config->legacy_internal_secret)&&
        canonical_cookie(s->cookie,canonical)&&auth_hash(r->db,hash)&&unicode_nonblank(hash)&&
        vr_auth_admin_cookie_valid(r->config->legacy_internal_secret,hash,canonical);
    vr_crypto_clear(hash,sizeof(hash));vr_crypto_clear(canonical,sizeof(canonical));vr_crypto_clear(s->cookie,sizeof(s->cookie));atomic_store(&s->auth,ok?1:4401);
    release(s);atomic_fetch_sub(&r->auth_inflight,1U);return NULL;
}

/* B177 native V2 admission. No trusted raw listener constructor, issuer,
 * or registration exists. Manual compile flags cannot create authority.
 * Future worker ownership must keep r/config/db/request alive until the
 * worker returns and all permits/sessions have been settled before destroy. */
typedef struct {vr_desktop_span value;size_t occurrences;} raw_header;
struct vr_realtime_v2_request {
    vr_realtime *rt;
    const void *connection_identity;
    uint64_t generation;
    vr_desktop_span method,target,http_version;
    raw_header internal_token,authorization,origin,host;
    /* Exact raw singleton counts/spans, parsed by trusted H1 capture,
     * never reconstructed from normalized LWS headers. */
    raw_header connection,upgrade,ws_version,ws_key,extensions,protocols;
    raw_header content_length,transfer_encoding,expect;
    bool no_body,parser_boundary_exact;
    const vr_desktop_span *cookies;
    size_t cookie_count;
    bool raw_valid,ordered_headers,upgrade_valid,worker_lease;
    atomic_bool consumed;
};
struct vr_realtime_v2_permit {
    vr_realtime *rt;
    const vr_realtime_v2_request *request;
    const void *connection_identity;
    uint64_t generation;
    int64_t deadline;
    unsigned auth; /* 1 or the original post-upgrade close code */
    char accept[29]; /* RFC6455 proof bound to same request */
};
static bool v2_authority(void){return false;}
static bool raw_eq(vr_desktop_span s,const char *text){
    size_t n=strlen(text);return s.data&&s.length==n&&!memcmp(s.data,text,n);
}
static bool raw_header_bound(raw_header h){
    return h.occurrences<=1U&&(!h.occurrences?!h.value.length:
        h.value.data&&h.value.length<4096U);
}
static bool raw_visible(vr_desktop_span s){
    if(!s.data)return false;
    for(size_t i=0;i<s.length;i++){
        unsigned char c=(unsigned char)s.data[i];if(c<32U||c>=127U)return false;
    }
    return true;
}
/* Conservative literal H1 subset: no token-list aliases, OWS reconstruction,
 * extension/subprotocol negotiation or alternate framing. Unsupported
 * valid Rust inputs are qualification holds rather than accepted upgrades. */
static bool raw_ascii_ieq(vr_desktop_span s,const char *text){
    size_t n=strlen(text);if(!s.data||s.length!=n)return false;
    for(size_t i=0;i<n;i++){
        unsigned char a=(unsigned char)s.data[i],b=(unsigned char)text[i];
        if(a>='A'&&a<='Z')a=(unsigned char)(a-'A'+'a');
        if(b>='A'&&b<='Z')b=(unsigned char)(b-'A'+'a');
        if(a!=b)return false;
    }
    return true;
}
static bool connection_upgrade(raw_header h){
    if(h.occurrences!=1U||!raw_header_bound(h)||!raw_visible(h.value))return false;
    /* Only upgrade, optionally a single keep-alive token; all other tokens,
     * duplicate Upgrade/Keep-Alive, tabs and empty segments held. */
    bool upgrade=false,keep=false;size_t at=0U;
    while(at<h.value.length){
        size_t end=at;while(end<h.value.length&&h.value.data[end]!=',')end++;
        size_t first=at,last=end;
        while(first<last&&h.value.data[first]==' ')first++;
        while(last>first&&h.value.data[last-1U]==' ')last--;
        vr_desktop_span t={.data=h.value.data+first,.length=last-first};
        if(raw_ascii_ieq(t,"upgrade")&&!upgrade)upgrade=true;
        else if(raw_ascii_ieq(t,"keep-alive")&&!keep)keep=true;
        else return false;
        if(end==h.value.length)break;
        at=end+1U;if(at==h.value.length)return false;
    }
    return upgrade;
}
static bool absent_header(raw_header h){return h.occurrences==0U&&h.value.length==0U;}
static bool v2_h1_accept(const vr_realtime_v2_request *q,char accept[29]){
    if(!q->parser_boundary_exact||!q->no_body||!raw_eq(q->http_version,"HTTP/1.1")||
       !raw_eq(q->method,"GET")||!raw_eq(q->target,"/api/v2/ws/events")||
       q->host.occurrences!=1U||!raw_header_bound(q->host)||!raw_visible(q->host.value)||!q->host.value.length||
       !connection_upgrade(q->connection)||q->upgrade.occurrences!=1U||
       !raw_header_bound(q->upgrade)||!raw_ascii_ieq(q->upgrade.value,"websocket")||
       q->ws_version.occurrences!=1U||!raw_header_bound(q->ws_version)||!raw_eq(q->ws_version.value,"13")||
       q->ws_key.occurrences!=1U||!raw_header_bound(q->ws_key)||q->ws_key.value.length!=24U||
       !absent_header(q->extensions)||!absent_header(q->protocols)||
       !absent_header(q->transfer_encoding)||!absent_header(q->expect)||
       !(absent_header(q->content_length)||(q->content_length.occurrences==1U&&
          raw_header_bound(q->content_length)&&raw_eq(q->content_length.value,"0"))))return false;
    /* Canonical padded base64 of exactly 16 bytes. DecodeBlock includes the
     * two padded bytes; roundtrip rejects stray bits/noncanonical forms. */
    const unsigned char *key=(const unsigned char*)q->ws_key.value.data;
    for(size_t i=0;i<22U;i++){
        unsigned char c=key[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='+'||c=='/'))return false;
    }
    if(key[22]!='='||key[23]!='=')return false;
    unsigned char decoded[18],encoded[25],digest[EVP_MAX_MD_SIZE],proof[29];
    static const char guid[]="258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char material[24U+sizeof(guid)-1U];
    bool ok=false;unsigned int digest_n=0U;
    if(EVP_DecodeBlock(decoded,key,24)!=18||EVP_EncodeBlock(encoded,decoded,16)!=24||
       memcmp(encoded,key,24U))goto done;
    memcpy(material,key,24U);memcpy(material+24U,guid,sizeof(guid)-1U);
    /* SHA1 mandated by RFC6455, only public handshake material, not an
     * authentication hash. EVP failure holds; no fake accept value. */
    if(EVP_Digest(material,sizeof(material),digest,&digest_n,EVP_sha1(),NULL)!=1||
       digest_n!=20U||EVP_EncodeBlock(proof,digest,20)!=28)goto done;
    memcpy(accept,proof,28U);accept[28]='\0';ok=true;
done:
    vr_crypto_clear(decoded,sizeof(decoded));vr_crypto_clear(encoded,sizeof(encoded));
    vr_crypto_clear(digest,sizeof(digest));vr_crypto_clear(proof,sizeof(proof));vr_crypto_clear(material,sizeof(material));
    return ok;
}
static bool v2_request_bound(const vr_realtime_v2_request *q){
    if(!q->raw_valid||!q->ordered_headers||!q->upgrade_valid||!q->worker_lease||
       !q->connection_identity||!q->generation||q->cookie_count>128U||
       (q->cookie_count&&!q->cookies)||!raw_header_bound(q->internal_token)||
       !raw_header_bound(q->authorization)||!raw_header_bound(q->origin)||!raw_header_bound(q->host))return false;
    size_t total=0;
    for(size_t i=0;i<q->cookie_count;i++){
        vr_desktop_span s=q->cookies[i];
        if(!s.data||s.length>8192U||s.length>32768U-total)return false;
        total+=s.length;
    }
    return true;
}
static bool v2_active(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return false;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000<deadline&&(!cancel||!atomic_load(cancel));
}
static bool v2_token(const vr_config *c,const vr_realtime_v2_request *q){
    /* Outer original precedence: internal-token presence wins even when
     * invalid/empty; then Authorization, exact case-sensitive Bearer prefix.
     * Config empty/null/overbound deliberately held rather than empty match. */
    if(!c||!c->internal_token)return false;
    size_t n=strnlen(c->internal_token,4096U);if(!n||n>=4096U)return false;
    raw_header chosen=q->internal_token.occurrences?q->internal_token:q->authorization;
    if(!chosen.occurrences||!raw_visible(chosen.value))return false;
    vr_desktop_span s=chosen.value;
    if(s.length>=7U&&!memcmp(s.data,"Bearer ",7U)){s.data+=7U;s.length-=7U;}
    return n==s.length&&vr_crypto_constant_time_equal((const unsigned char*)c->internal_token,
        (const unsigned char*)s.data,n);
}
static bool v2_cookie(vr_realtime *r,const vr_realtime_v2_request *q){
    /* Original Rust selects first eligible named cookie across ordered raw
     * headers. Reuse B93 extraction and B77 canonical expiry/MAC validation;
     * no fallback after first selected invalid/empty cookie. */
    vr_desktop_span selected={0};
    char raw[4096]={0},canonical[4096]={0},hash[512]={0};
    static const char prefix[]="videoroll_admin_device=";
    bool ok=false;
    if(atomic_load(&r->stop)||!unicode_nonblank(r->config->legacy_internal_secret)||
       !vr_desktop_cookie_extract(q->cookies,q->cookie_count,&selected)||!selected.length||
       selected.length>=2048U||memchr(selected.data,0,selected.length))goto done;
    memcpy(raw,prefix,sizeof(prefix)-1U);memcpy(raw+sizeof(prefix)-1U,selected.data,selected.length);
    ok=canonical_cookie(raw,canonical)&&auth_hash(r->db,hash)&&unicode_nonblank(hash)&&
        vr_auth_admin_cookie_valid(r->config->legacy_internal_secret,hash,canonical);
done:
    vr_crypto_clear(raw,sizeof(raw));vr_crypto_clear(canonical,sizeof(canonical));vr_crypto_clear(hash,sizeof(hash));
    return ok;
}
static bool v2_origin(const vr_realtime_v2_request *q){
    return q->origin.occurrences&&q->host.occurrences&&raw_visible(q->origin.value)&&raw_visible(q->host.value)&&
        vr_realtime_origin_allowed(q->origin.value.data,q->origin.value.length,q->host.value.data,q->host.value.length);
}
void vr_realtime_v2_permit_discard(vr_realtime_v2_permit **owned){
    if(owned&&*owned){vr_realtime_v2_permit *p=*owned;*owned=NULL;vr_crypto_clear(p,sizeof(*p));free(p);}
}
unsigned vr_realtime_v2_prepare(vr_realtime *r,vr_realtime_v2_request *q,
    int64_t deadline,const atomic_bool *cancel,vr_realtime_v2_permit **out){
    if(!out||*out)return 409U;
    if(!v2_authority())return 501U;
    if(!r||!q||q->rt!=r||!v2_request_bound(q)||!r->config||!r->db||
       atomic_load(&r->stop)||!v2_active(deadline,cancel))return 503U;
    bool unused=false;if(!atomic_compare_exchange_strong(&q->consumed,&unused,true))return 409U;
    if(!raw_eq(q->method,"GET")||!raw_eq(q->target,"/api/v2/ws/events"))return 404U;
    /* DB work only on a qualified off-loop worker; share existing B77
     * auth pressure counter, no WSI access, no middleware on callback. */
    if(atomic_fetch_add(&r->auth_inflight,1U)>=AUTH_LIMIT){
        atomic_fetch_sub(&r->auth_inflight,1U);return 503U;
    }
    unsigned result=503U,inner=4401U;
    if(!v2_active(deadline,cancel)||atomic_load(&r->stop))goto done;
    bool outer=v2_token(r->config,q)||v2_cookie(r,q);
    if(!v2_active(deadline,cancel)||atomic_load(&r->stop))goto done;
    if(!outer){result=401U;goto done;}
    char accept[29]={0};
    if(!v2_h1_accept(q,accept)){result=503U;goto done;} /* unsupported framing hold, not exact Rust error */
    /* The original inner handler checks origin FIRST, then authenticates
     * cookie independently; do NOT reuse outer cookie/token result. */
    if(!v2_origin(q))inner=4403U;
    else if(v2_cookie(r,q))inner=1U;
    if(!v2_active(deadline,cancel)||atomic_load(&r->stop))goto done;
    vr_realtime_v2_permit *permit=calloc(1,sizeof(*permit));
    if(!permit){result=500U;goto done;}
    permit->rt=r;permit->request=q;permit->connection_identity=q->connection_identity;
    permit->generation=q->generation;permit->deadline=deadline;permit->auth=inner;
    memcpy(permit->accept,accept,sizeof(permit->accept));
    *out=permit;result=101U; /* PLAN, never sends an upgrade */
done:
    atomic_fetch_sub(&r->auth_inflight,1U);return result;
}
static vr_realtime_session *session_allocate(vr_realtime *r,unsigned auth){
    /* All session creation/close occurs on the same qualified loop owner. */
    if(atomic_load(&r->connections)>=WS_LIMIT)return NULL;
    vr_realtime_session *s=calloc(1,sizeof(*s));if(!s)return NULL;
    s->rt=r;atomic_init(&s->refs,1U);atomic_init(&s->auth,(int)auth);atomic_fetch_add(&r->connections,1U);
    return s;
}
bool vr_realtime_v2_claim(vr_realtime *r,vr_realtime_v2_request *q,
    vr_realtime_v2_permit **owned,const atomic_bool *cancel,vr_realtime_session **out,
    vr_realtime_v2_upgrade_plan *plan){
    if(!owned||!*owned||!out||*out||!plan||plan->status||!v2_authority())return false;
    for(size_t i=0;i<sizeof(plan->accept);i++)if(plan->accept[i])return false;
    vr_realtime_v2_permit *p=*owned;
    if(!r||!q||p->rt!=r||p->request!=q||q->rt!=r||
       p->connection_identity!=q->connection_identity||p->generation!=q->generation||
       !atomic_load(&q->consumed))return false; /* wrong owner cannot consume */
    unsigned auth=p->auth;char accept[29]={0};
    bool current=v2_request_bound(q)&&!atomic_load(&r->stop)&&v2_active(p->deadline,cancel)&&
        v2_h1_accept(q,accept)&&!memcmp(accept,p->accept,sizeof(accept))&&
        (auth==1U||auth==4401U||auth==4403U);
    vr_realtime_v2_permit_discard(owned); /* one use even on allocation failure */
    if(!current)return false;
    *out=session_allocate(r,auth);
    if(!*out)return false;
    memcpy(plan->accept,accept,sizeof(plan->accept));plan->status=101U;
    return true; /* one-use response PLAN, not actual wire or established */
}

/* Existing live LWS path remains V1-only; B177 has no active raw listener
 * or permit issuer. Bare and V2 still return HTTP404 until qualification. */
static bool v1_path(struct lws *wsi){
    char path[128];return header_copy(wsi,WSI_TOKEN_GET_URI,path,sizeof(path))&&!strcmp(path,"/api/v1/ws/events");
}
int vr_realtime_http_confirm(vr_realtime *r,struct lws *wsi){
    if(!v1_path(wsi))return lws_return_http_status(wsi,HTTP_STATUS_NOT_FOUND,NULL)<0?-1:1;
    if(!r)return lws_return_http_status(wsi,HTTP_STATUS_SERVICE_UNAVAILABLE,NULL)<0?-1:1;
    return 0;
}
int vr_realtime_filter(vr_realtime *r,struct lws *wsi,vr_realtime_session **out){
    if(!r||*out||!v1_path(wsi))return -1;
    vr_realtime_session *s=session_allocate(r,0U);if(!s)return -1;
    if(!origin_allowed(wsi))atomic_store(&s->auth,4403);
    else if(!header_copy(wsi,WSI_TOKEN_HTTP_COOKIE,s->cookie,sizeof(s->cookie)))atomic_store(&s->auth,4401);
    *out=s;return 0;
}
int vr_realtime_established(struct lws *wsi,vr_realtime_session *s){
    if(!s)return -1;s->opened=true;s->auth_deadline=now_ms()+5000;
    if(atomic_load(&s->auth)==0){
        if(atomic_fetch_add(&s->rt->auth_inflight,1U)>=AUTH_LIMIT){
            atomic_fetch_sub(&s->rt->auth_inflight,1U);atomic_store(&s->auth,4401);
        }else{
            pthread_t t;atomic_fetch_add(&s->refs,1U);
            if(pthread_create(&t,NULL,auth_main,s)){release(s);atomic_fetch_sub(&s->rt->auth_inflight,1U);atomic_store(&s->auth,4401);}
            else pthread_detach(t);
        }
    }
    lws_set_timer_usecs(wsi,1U);return 0;
}
void vr_realtime_close(vr_realtime_session **p){
    vr_realtime_session *s=*p;if(!s)return;*p=NULL;
    for(unsigned i=0;i<3U;i++)if(vr_realtime_has_topic(&s->state.subscribed,interests[i]))atomic_fetch_sub(&s->rt->interest[i],1U);
    atomic_fetch_sub(&s->rt->connections,1U);release(s);
}
static bool enqueue(struct lws *wsi,vr_realtime_session *s,const char *text,size_t n){
    if(n>TX_BYTES-s->tx_bytes||s->tx_n==TX_COUNT)return false;
    size_t i=(s->tx_read+s->tx_n)%TX_COUNT;
    unsigned char *p=malloc(LWS_PRE+n);if(!p)return false;memcpy(p+LWS_PRE,text,n);
    s->tx[i]=(out_frame){.wire=p,.len=n,.since=now_ms()};s->tx_n++;s->tx_bytes+=n;
    lws_callback_on_writable(wsi);return true;
}
static bool emit_owned(struct lws *wsi,vr_realtime_session *s,char *raw){
    bool ok=!raw||enqueue(wsi,s,raw,strlen(raw));free(raw);return ok;
}
static bool consume_notice(struct lws *wsi,vr_realtime_session *s,const notice *n){
    char id[37],at[40],*out=NULL;
    if(!uuid_new(id)||!timestamp(at)||!vr_realtime_notification(&s->state,n->raw,n->len,id,at,&out)){free(out);return false;}
    return emit_owned(wsi,s,out);
}
static bool poll_notices(struct lws *wsi,vr_realtime_session *s){
    vr_realtime *r=s->rt;
    for(unsigned k=0;k<RING_SIZE;k++){
        notice n={0};pthread_mutex_lock(&r->lock);
        if(r->seq-s->cursor>RING_SIZE){s->cursor=r->seq;pthread_mutex_unlock(&r->lock);vr_realtime_gap(&s->state);return true;}
        if(s->cursor==r->seq){pthread_mutex_unlock(&r->lock);return true;}
        n=r->ring[++s->cursor%RING_SIZE];pthread_mutex_unlock(&r->lock);
        if(n.seq!=s->cursor){vr_realtime_gap(&s->state);continue;}
        if(!consume_notice(wsi,s,&n))return false;
    }return true;
}
static bool message(struct lws *wsi,vr_realtime_session *s){
    vr_realtime_topics previous=s->state.subscribed;
    char *out=NULL;unsigned close=0;bool clear_login=false;
    bool ok=vr_realtime_client(&s->state,(const char *)s->rx,s->received,&out,&close,&clear_login);
    s->received=0;s->rx_pending=false;
    if(!ok||close){free(out);return false;}
    for(unsigned i=0;i<3U;i++){
        bool old=vr_realtime_has_topic(&previous,interests[i]),cur=vr_realtime_has_topic(&s->state.subscribed,interests[i]);
        if(cur&&!old){atomic_fetch_add(&s->rt->interest[i],1U);s->pending[i]=false;}
        if(old&&!cur){atomic_fetch_sub(&s->rt->interest[i],1U);s->pending[i]=false;}
    }
    if(clear_login)login_clear(s);
    return emit_owned(wsi,s,out);
}
int vr_realtime_receive(struct lws *wsi,vr_realtime_session *s,const void *data,size_t n){
    if(!s)return -1;
    if(s->closing_code)return 0;
    int auth=atomic_load(&s->auth);
    if(!s->ready&&(auth==4401||auth==4403))return close_code(wsi,s,(unsigned)auth,"authentication or origin rejected");
    if(s->rx_pending)return -1;
    if(!s->rx_active){s->binary=lws_frame_is_binary(wsi)!=0;s->received=0;s->rx_active=true;}
    if(!s->binary){
        if(n>MAX_MSG-s->received)return close_code(wsi,s,1009U,"message too large");
        memcpy(s->rx+s->received,data,n);s->received+=n;
    }
    if(!lws_is_final_fragment(wsi)||lws_remaining_packet_payload(wsi))return 0;
    s->rx_active=false;
    if(s->binary)return 0;
    if(!s->ready){s->rx_pending=true;return 0;}
    return message(wsi,s)?0:-1;
}
typedef struct {struct lws *wsi;vr_realtime_session *s;} login_emit_ctx;
static bool login_emit(void *arg,const char *data,size_t n){
    login_emit_ctx *ctx=arg;char id[37],at[40],*out=NULL;
    if(!uuid_new(id)||!timestamp(at)||!vr_realtime_snapshot("publishing",data,n,id,at,&out)){free(out);return false;}
    return emit_owned(ctx->wsi,ctx->s,out);
}
static bool poll_snapshots(struct lws *wsi,vr_realtime_session *s,uint64_t now){
    static const vr_realtime_clock_branch branches[]={VR_REALTIME_CLOCK_QUEUE,VR_REALTIME_CLOCK_RESOURCES,VR_REALTIME_CLOCK_LOGIN};
    for(unsigned i=0;i<3U;i++){
        if(!vr_realtime_has_topic(&s->state.subscribed,interests[i]))continue;
        vr_realtime *r=s->rt;uint64_t scheduled;
        if(!s->pending[i]&&vr_realtime_clock_consume(&s->clock,branches[i],now,&s->state.subscribed,false,&scheduled)==VR_REALTIME_TICK_FIRED){
            pthread_mutex_lock(&r->lock);s->seen[i]=r->samples[i].seq;pthread_mutex_unlock(&r->lock);
            s->pending[i]=true;atomic_store(&r->force[i],true);
        }
        if(!s->pending[i])continue;
        char *json=NULL;bool completed=false;
        pthread_mutex_lock(&r->lock);
        if(r->samples[i].seq!=s->seen[i]){completed=true;if(r->samples[i].json)json=strdup(r->samples[i].json);}
        pthread_mutex_unlock(&r->lock);
        if(!completed)continue;s->pending[i]=false;if(!json)continue;
        bool ok;
        if(i==2U){
            login_emit_ctx ctx={wsi,s};ok=vr_realtime_login_poll(&s->login,&s->state,json,strlen(json),login_emit,&ctx);
        }else{
            char id[37],*out=NULL;
            ok=uuid_new(id)&&vr_realtime_snapshot(interests[i],json,strlen(json),id,NULL,&out);
            if(ok)ok=emit_owned(wsi,s,out);else free(out);
        }
        free(json);if(!ok)return false;
    }return true;
}
int vr_realtime_timer(struct lws *wsi,vr_realtime_session *s){
    if(!s||!s->opened)return -1;
    int64_t now=now_ms();
    if(s->closing_code){if(now-s->closing_since>=5000)return -1;lws_set_timer_usecs(wsi,TIMER_USEC);return 0;}
    if((s->tx_n&&now-s->tx[s->tx_read].since>=5000)||(s->drain_since&&now-s->drain_since>=5000))return close_code(wsi,s,1013U,"send timeout");
    uint64_t nano=(uint64_t)now*1000000U,scheduled;
    if(!s->ready){
        int auth=atomic_load(&s->auth);
        if(auth==4401||auth==4403||(!auth&&now>=s->auth_deadline))return close_code(wsi,s,auth==4403?4403U:4401U,"authentication or origin rejected");
        if(auth==1){
            s->ready=true;uint64_t anchors[VR_REALTIME_CLOCK_COUNT]={nano,nano,nano,nano,nano};
            pthread_mutex_lock(&s->rt->lock);s->cursor=s->rt->seq;pthread_mutex_unlock(&s->rt->lock);
            char id[37],*out=NULL;
            if(!vr_realtime_clock_init(&s->clock,anchors)||!uuid_new(id)||!vr_realtime_ready(id,&out)){free(out);return -1;}
            if(!emit_owned(wsi,s,out)||(s->rx_pending&&!message(wsi,s)))return -1;
        }
    }else{
        if(!poll_notices(wsi,s))return -1;
        char *out=NULL;
        if(vr_realtime_clock_consume(&s->clock,VR_REALTIME_CLOCK_HEARTBEAT,nano,&s->state.subscribed,false,&scheduled)==VR_REALTIME_TICK_FIRED){
            if(!vr_realtime_heartbeat(&out)){free(out);return -1;}
            if(!emit_owned(wsi,s,out))return -1;
        }
        out=NULL;
        if(vr_realtime_clock_consume(&s->clock,VR_REALTIME_CLOCK_FLUSH,nano,&s->state.subscribed,s->state.dirty.count>0U,&scheduled)==VR_REALTIME_TICK_FIRED){
            if(!vr_realtime_flush(&s->state,&out)){free(out);return -1;}
            if(!emit_owned(wsi,s,out))return -1;
        }
        if(!poll_snapshots(wsi,s,nano))return -1;
    }
    lws_set_timer_usecs(wsi,TIMER_USEC);return 0;
}
int vr_realtime_writeable(struct lws *wsi,vr_realtime_session *s){
    if(!s)return 0;
    if(s->closing_code){
        lws_close_reason(wsi,(enum lws_close_status)s->closing_code,(unsigned char *)s->closing_reason,strlen(s->closing_reason));return -1;
    }
    if(lws_partial_buffered(wsi)){if(!s->drain_since)s->drain_since=now_ms();lws_callback_on_writable(wsi);return 0;}
    s->drain_since=0;
    if(!s->tx_n)return 0;
    out_frame *f=&s->tx[s->tx_read];
    if(now_ms()-f->since>=5000)return -1;
    int n=lws_write(wsi,f->wire+LWS_PRE,f->len,LWS_WRITE_TEXT);
    if(n<0||(size_t)n!=f->len)return -1;
    s->tx_bytes-=f->len;free(f->wire);*f=(out_frame){0};s->tx_n--;s->tx_read=(s->tx_read+1U)%TX_COUNT;
    if(lws_partial_buffered(wsi))s->drain_since=now_ms();
    if(s->tx_n||s->drain_since)lws_callback_on_writable(wsi);
    return 0;
}
