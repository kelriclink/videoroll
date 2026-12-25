#define _POSIX_C_SOURCE 200809L
#include "videoroll/remote_youtube_ingress.h"
#include "videoroll/crypto.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define REMOTE_BODY_MAX (32U*1024U)
#define REMOTE_HEADER_MAX 8192U
#define REMOTE_HEADER_TOTAL (64U*1024U)
#define REMOTE_HEADER_COUNT 64U
#define REMOTE_AUTH_MAX 519U /* "Bearer " + 512 */
#define REMOTE_KEY_MAX 255U
#define REMOTE_REPLY_MAX (64U*1024U)
#define REMOTE_BODY_SLOTS 32U
#define REMOTE_WORK_SLOTS 8U
#define REMOTE_DEADLINE_MS 60000
typedef struct {const unsigned char *bytes;size_t length;} span;
typedef struct {span name,value;} occurrence;
typedef enum {REMOTE_FIXED=1,REMOTE_CHUNKED} framing;
typedef enum {REMOTE_AUTH_WORKER=1,REMOTE_DISPATCH_WORKER} worker_role;
typedef enum {REMOTE_TICKET_BODY=0,REMOTE_TICKET_READY,REMOTE_TICKET_EXECUTED,REMOTE_TICKET_REJECTED} ticket_state;
static unsigned char listener_authority,worker_authority; /* unminted identities */
typedef struct {
    const unsigned char *authority;
    vr_db_pool *database; /* qualified private DB only; outlives all tickets */
    atomic_bool stopped;
    atomic_uint body_slots,work_slots;
} remote_ingress_owner;
struct vr_remote_listener_request {
    const unsigned char *authority;
    remote_ingress_owner *owner;
    uint64_t generation;
    /* Private unique immutable frame identity bound by future listener to
     * this exact raw target, header block and body frame. Not a credential. */
    unsigned char frame_identity[32];
    span method,raw_target;
    const occurrence *ordered_headers;size_t header_count;
    framing body_framing;
    uint64_t content_length;
    /* These are private listener evidence, NOT caller proof parameters.
     * Before any constructor is qualified it must prove raw pre-normalized
     * H1 target, exact Hyper-like ordered normalized HeaderValues, parser
     * framing and exclusive raw request/EOF/cancellation ownership. */
    bool raw_h1_proved,ordered_headers_proved,framing_proved;
    atomic_bool claimed,cancel,end_confirmed,body_error,body_read_enabled;
};
struct vr_remote_ingress_worker {
    const unsigned char *authority;
    remote_ingress_owner *owner;
    vr_remote_listener_request *request;
    uint64_t generation;
    unsigned char frame_identity[32];
    worker_role role;
    atomic_bool claimed;
};
struct vr_remote_ingress_ticket {
    remote_ingress_owner *owner;
    vr_db_pool *bound_database;
    vr_remote_listener_request *request;
    uint64_t generation;
    unsigned char frame_identity[32];
    framing body_framing;
    uint64_t content_length;
    int64_t started,deadline;
    vr_remote_preflight *preflight;
    unsigned char *body;
    size_t used;
    ticket_state state;
    bool body_slot,work_slot;
};
/* No production or fixture constructor: even a macro/caller cannot
 * authorize this path. B100's independent hard-off gate also remains. */
static bool ingress_authority(void){return false;}
static unsigned reject(vr_error *e,unsigned status,const char *detail){
    vr_error_set(e,status==413U?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,"%s",detail);return status;
}
static int64_t clock_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool slot_take(atomic_uint *slot,unsigned limit){
    unsigned prior=atomic_load(slot);
    while(prior<limit)if(atomic_compare_exchange_weak(slot,&prior,prior+1U))return true;
    return false;
}
static bool exact(span s,const char *literal){
    size_t n=strlen(literal);return s.bytes&&s.length==n&&!memcmp(s.bytes,literal,n);
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool iequal(span s,const char *literal){
    size_t n=strlen(literal);if(!s.bytes||s.length!=n)return false;
    for(size_t i=0;i<n;i++)if(lower(s.bytes[i])!=(unsigned char)literal[i])return false;
    return true;
}
static bool tchar(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        (c&&strchr("!#$%&'*+-.^_`|~",(int)c)!=NULL);
}
static bool query_byte(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        (c&&strchr("-._~!$&'()*+,;=:@/?%",(int)c)!=NULL);
}
static bool post_raw_target(const vr_remote_listener_request *r){
    /* Origin-form only, literal path before the first literal query '?'.
     * No percent decoding, slash/dot normalization, absolute URI or alias.
     * Query is not auth and is never copied/logged; conservative URI subset. */
    static const char path[]="/remote/auto/youtube";
    if(!exact(r->method,"POST")||!r->raw_target.bytes||r->raw_target.length<sizeof(path)-1U||
       r->raw_target.length>4096U||memcmp(r->raw_target.bytes,path,sizeof(path)-1U))return false;
    size_t at=sizeof(path)-1U;
    if(at==r->raw_target.length)return true;
    if(r->raw_target.bytes[at++]!='?')return false;
    for(;at<r->raw_target.length;at++){
        unsigned char c=r->raw_target.bytes[at];
        if(!query_byte(c))return false;
        if(c=='%'){
            if(r->raw_target.length-at<3U)return false;
            for(size_t k=1U;k<=2U;k++){
                unsigned char hex=lower(r->raw_target.bytes[at+k]);
                if(!((hex>='0'&&hex<='9')||(hex>='a'&&hex<='f')))return false;
            }
            at+=2U;
        }
    }
    return true;
}
static bool header_value_wire(span v){
    if(!v.bytes&&v.length)return false;
    for(size_t i=0;i<v.length;i++){
        unsigned char c=v.bytes[i];
        /* http::HeaderValue wire syntax allows obs-text but not controls
         * other than HTAB; to_str is checked separately for relevant first
         * fields. Unknown later occurrences are not used for auth. */
        if((c<32U&&c!='\t')||c==127U)return false;
    }
    return true;
}
static bool visible(span v){
    for(size_t i=0;i<v.length;i++)if(v.bytes[i]>126U||(v.bytes[i]<32U&&v.bytes[i]!='\t'))return false;
    return true;
}
static span ows_trim(span v){
    while(v.length&&(v.bytes[0]==' '||v.bytes[0]=='\t')){++v.bytes;--v.length;}
    while(v.length&&(v.bytes[v.length-1U]==' '||v.bytes[v.length-1U]=='\t'))--v.length;
    return v;
}
static bool parse_length(span v,uint64_t *out){
    v=ows_trim(v);if(!v.length)return false;uint64_t length=0;
    for(size_t i=0;i<v.length;i++){
        unsigned char c=v.bytes[i];if(c<'0'||c>'9')return false;unsigned digit=(unsigned)(c-'0');
        if(length>(UINT64_MAX-digit)/10U)return false;length=length*10U+digit;
    }
    *out=length;return true;
}
static bool connection_upgrade(span v){
    size_t p=0;
    while(p<v.length){
        size_t start=p;while(p<v.length&&v.bytes[p]!=',')++p;
        span token=ows_trim((span){v.bytes+start,p-start});
        if(iequal(token,"upgrade")||iequal(token,"http2-settings"))return true;
        if(p<v.length)++p;
    }
    return false;
}
static bool raw_header_projection(const vr_remote_listener_request *r,char auth[REMOTE_AUTH_MAX+1U],
    char key[REMOTE_KEY_MAX+1U]){
    if(r->header_count>REMOTE_HEADER_COUNT||(r->header_count&&!r->ordered_headers))return false;
    span first_auth={0},first_key={0};bool got_auth=false,got_key=false,got_length=false,got_transfer=false;
    uint64_t content_length=0;size_t total=0;
    for(size_t i=0;i<r->header_count;i++){
        occurrence h=r->ordered_headers[i];
        if(!h.name.bytes||!h.name.length||h.name.length>128U||h.value.length>REMOTE_HEADER_MAX||
           h.name.length>REMOTE_HEADER_TOTAL-total)return false;
        total+=h.name.length;if(h.value.length>REMOTE_HEADER_TOTAL-total)return false;total+=h.value.length;
        for(size_t j=0;j<h.name.length;j++)if(!tchar(h.name.bytes[j]))return false;
        if(!header_value_wire(h.value)||iequal(h.name,"upgrade")||iequal(h.name,"http2-settings")||
           (iequal(h.name,"connection")&&connection_upgrade(h.value)))return false;
        if(iequal(h.name,"authorization")&&!got_auth){first_auth=h.value;got_auth=true;}
        else if(iequal(h.name,"idempotency-key")&&!got_key){first_key=h.value;got_key=true;}
        else if(iequal(h.name,"content-length")){
            if(got_length||got_transfer||!parse_length(h.value,&content_length))return false;
            got_length=true;
        }else if(iequal(h.name,"transfer-encoding")){
            if(got_transfer||got_length||!iequal(ows_trim(h.value),"chunked"))return false;
            got_transfer=true;
        }
    }
    /* Conservative qualified H1 framing. Ambiguous repeated CL/TE and
     * coding chains held (even if a Rust parser accepts some duplicates).
     * DO NOT apply body-size limits until B100 auth + key succeeds. */
    if(got_transfer){
        if(r->body_framing!=REMOTE_CHUNKED||r->content_length)return false;
    }else if(r->body_framing!=REMOTE_FIXED||r->content_length!=content_length)return false;
    /* Rust HeaderMap::get picks first; HeaderValue::to_str visible ASCII
     * plus HTAB. Invalid/oversized first value maps to "" rather than an
     * early status, preserving config403/auth401/hash429/key400 order. */
    if(got_auth&&visible(first_auth)&&first_auth.length<=REMOTE_AUTH_MAX){
        if(first_auth.length)memcpy(auth,first_auth.bytes,first_auth.length);
        auth[first_auth.length]=0;
    }
    if(got_key&&visible(first_key)){
        first_key=ows_trim(first_key);
        if(first_key.length<=REMOTE_KEY_MAX){
            if(first_key.length)memcpy(key,first_key.bytes,first_key.length);
            key[first_key.length]=0;
        }
    }
    return true;
}
static bool nonzero_identity(const unsigned char id[32]){
    unsigned char nonzero=0;for(size_t i=0;i<32U;i++)nonzero|=id[i];return nonzero!=0;
}
static bool request_owner(const vr_remote_listener_request *r){
    return r&&r->authority==&listener_authority&&r->owner&&r->owner->authority==&listener_authority&&
        r->generation&&nonzero_identity(r->frame_identity)&&r->owner->database&&r->raw_h1_proved&&r->ordered_headers_proved&&r->framing_proved;
}
static bool worker_take(vr_remote_ingress_worker *w,const vr_remote_listener_request *r,worker_role role){
    return w&&w->authority==&worker_authority&&w->owner==r->owner&&w->request==r&&w->generation==r->generation&&
        vr_crypto_constant_time_equal(w->frame_identity,r->frame_identity,32U)&&
        w->role==role&&!atomic_exchange(&w->claimed,true);
}
static bool request_live(const vr_remote_listener_request *r){
    return request_owner(r)&&!atomic_load(&r->owner->stopped)&&!atomic_load(&r->cancel);
}
static bool ticket_identity(const vr_remote_ingress_ticket *t,const vr_remote_listener_request *r,uint64_t generation){
    return t&&r&&r==t->request&&request_owner(r)&&r->owner==t->owner&&r->owner->database==t->bound_database&&r->generation==t->generation&&
        generation==t->generation&&vr_crypto_constant_time_equal(t->frame_identity,r->frame_identity,32U)&&
        r->body_framing==t->body_framing&&r->content_length==t->content_length;
}
static bool ticket_live(const vr_remote_ingress_ticket *t){
    if(!t||!ticket_identity(t,t->request,t->generation)||!request_live(t->request))return false;
    int64_t now=clock_ms();return now>=t->started&&now<t->deadline;
}
static void release_body(vr_remote_ingress_ticket *t){
    if(t->body){vr_crypto_clear(t->body,REMOTE_BODY_MAX);free(t->body);t->body=NULL;}
    t->used=0;
    if(ticket_identity(t,t->request,t->generation))atomic_store(&t->request->body_read_enabled,false);
    if(t->body_slot){(void)atomic_fetch_sub(&t->owner->body_slots,1U);t->body_slot=false;}
}
static void release_work(vr_remote_ingress_ticket *t){
    if(t->work_slot){(void)atomic_fetch_sub(&t->owner->work_slots,1U);t->work_slot=false;}
}
void vr_remote_ingress_ticket_free(vr_remote_ingress_ticket *t){
    if(!t)return;
    vr_remote_preflight_abort(&t->preflight);release_body(t);release_work(t);vr_crypto_clear(t,sizeof(*t));free(t);
}
static unsigned ticket_reject(vr_remote_ingress_ticket *t,vr_error *e,unsigned status,const char *detail){
    if(t&&t->state!=REMOTE_TICKET_EXECUTED){
        t->state=REMOTE_TICKET_REJECTED;vr_remote_preflight_abort(&t->preflight);release_body(t);release_work(t);
    }
    return reject(e,status,detail);
}
unsigned vr_remote_ingress_open(vr_remote_listener_request *r,vr_remote_ingress_worker *worker,
    vr_remote_ingress_ticket **out,vr_error *e){
    if(!ingress_authority())return reject(e,503U,"remote raw ingress not qualified");
    if(!out||*out||!e||!request_live(r)||atomic_load(&r->body_read_enabled)||atomic_exchange(&r->claimed,true)||
       !worker_take(worker,r,REMOTE_AUTH_WORKER))return reject(e,503U,"remote ingress ownership held");
    if(!post_raw_target(r))return reject(e,503U,"remote raw target outside qualified POST scope");
    /* Snapshot before the potentially slow PBKDF/DB read. Never bind an
     * old authorized digest to a replacement request/owner/generation. */
    remote_ingress_owner *bound_owner=r->owner;
    vr_db_pool *bound_db=bound_owner->database;
    uint64_t bound_generation=r->generation,bound_length=r->content_length;
    framing bound_framing=r->body_framing;
    unsigned char bound_identity[32];memcpy(bound_identity,r->frame_identity,sizeof(bound_identity));
    char auth[REMOTE_AUTH_MAX+1U]={0},key[REMOTE_KEY_MAX+1U]={0};
    if(!raw_header_projection(r,auth,key)){
        vr_crypto_clear(auth,sizeof(auth));vr_crypto_clear(key,sizeof(key));
        return reject(e,503U,"remote ordered headers or framing held");
    }
    int64_t start=clock_ms();
    if(start<0||start>INT64_MAX-REMOTE_DEADLINE_MS){
        vr_crypto_clear(auth,sizeof(auth));vr_crypto_clear(key,sizeof(key));return reject(e,503U,"remote request clock held");
    }
    /* Private off-reactor AUTH worker; B100 checks config then bearer/hash
     * then idempotency; no ledger reservation or body read/allocation. */
    vr_remote_preflight *preflight=NULL;
    const vr_remote_preflight_gate gate={.owned_database_validated=true,.raw_target_validated=true,.ordered_headers_validated=true};
    if(!request_live(r)||r->owner!=bound_owner||bound_owner->database!=bound_db||
       r->generation!=bound_generation||r->content_length!=bound_length||r->body_framing!=bound_framing||
       !vr_crypto_constant_time_equal(bound_identity,r->frame_identity,32U)||
       worker->owner!=bound_owner||worker->generation!=bound_generation||
       !vr_crypto_constant_time_equal(bound_identity,worker->frame_identity,32U)){
        vr_crypto_clear(auth,sizeof(auth));vr_crypto_clear(key,sizeof(key));
        return reject(e,503U,"remote auth request replaced before preflight");
    }
    int status=vr_remote_preflight_begin(bound_db,&gate,auth,key,&preflight,e);
    vr_crypto_clear(auth,sizeof(auth));vr_crypto_clear(key,sizeof(key));
    if(status!=200){
        vr_remote_preflight_abort(&preflight);
        return status>=400&&status<=599?(unsigned)status:reject(e,503U,"remote preflight outcome held");
    }
    int64_t now=clock_ms();
    if(!preflight||!request_live(r)||r->owner!=bound_owner||bound_owner->database!=bound_db||
       r->generation!=bound_generation||r->content_length!=bound_length||r->body_framing!=bound_framing||
       !vr_crypto_constant_time_equal(bound_identity,r->frame_identity,32U)||
       now<start||now>=start+REMOTE_DEADLINE_MS){
        vr_remote_preflight_abort(&preflight);return reject(e,503U,"remote authenticated request no longer owned");
    }
    if(atomic_load(&r->body_error)||(bound_framing==REMOTE_FIXED&&bound_length>REMOTE_BODY_MAX)){
        vr_remote_preflight_abort(&preflight);return reject(e,413U,"payload too large: remote YouTube request body exceeds 32 KiB");
    }
    if(!slot_take(&bound_owner->body_slots,REMOTE_BODY_SLOTS)){
        vr_remote_preflight_abort(&preflight);return reject(e,503U,"remote body owner capacity held");
    }
    vr_remote_ingress_ticket *t=calloc(1,sizeof(*t));
    if(!t){(void)atomic_fetch_sub(&bound_owner->body_slots,1U);vr_remote_preflight_abort(&preflight);return reject(e,503U,"remote body owner allocation held");}
    t->owner=bound_owner;t->bound_database=bound_db;t->request=r;t->generation=bound_generation;
    memcpy(t->frame_identity,bound_identity,sizeof(t->frame_identity));
    t->body_framing=bound_framing;t->content_length=bound_length;
    t->started=start;t->deadline=start+REMOTE_DEADLINE_MS;t->state=REMOTE_TICKET_BODY;t->body_slot=true;t->preflight=preflight;
    t->body=malloc(REMOTE_BODY_MAX);
    if(!t->body||!ticket_live(t)){vr_remote_ingress_ticket_free(t);return reject(e,503U,"remote body allocation or ownership held");}
    if(atomic_load(&r->body_error)){vr_remote_ingress_ticket_free(t);return reject(e,413U,"payload too large: remote YouTube request body exceeds 32 KiB");}
    /* Only now may a future listener deliver application body bytes.
     * Received socket bytes are not body delivery; no parser may feed them
     * before successful auth/key and this exact private permission. */
    if(atomic_exchange(&r->body_read_enabled,true)){vr_remote_ingress_ticket_free(t);return reject(e,503U,"remote body delivery permission held");}
    *out=t;vr_error_clear(e);return 200U;
}
unsigned vr_remote_ingress_feed(vr_remote_ingress_ticket *t,vr_remote_listener_request *r,
    uint64_t generation,size_t offset,const void *input,size_t length,vr_error *e){
    if(!ingress_authority())return reject(e,503U,"remote raw ingress not qualified");
    if(!t||t->state!=REMOTE_TICKET_BODY||!t->preflight||!t->body||!ticket_identity(t,r,generation)||!ticket_live(t))
        return ticket_reject(t,e,503U,"remote body request ownership held");
    if(atomic_load(&r->body_error))return ticket_reject(t,e,413U,"payload too large: remote YouTube request body exceeds 32 KiB");
    if(!atomic_load(&r->body_read_enabled)||atomic_load(&r->end_confirmed)||offset!=t->used||(!input&&length))
        return ticket_reject(t,e,503U,"remote body frame order held");
    if(length>REMOTE_BODY_MAX-t->used)return ticket_reject(t,e,413U,"payload too large: remote YouTube request body exceeds 32 KiB");
    if(t->body_framing==REMOTE_FIXED&&(uint64_t)t->used+(uint64_t)length>t->content_length)
        return ticket_reject(t,e,503U,"remote declared body framing held");
    if(length)memmove(t->body+t->used,input,length);
    t->used+=length;vr_error_clear(e);return 200U;
}
unsigned vr_remote_ingress_seal(vr_remote_ingress_ticket *t,vr_remote_listener_request *r,
    uint64_t generation,vr_error *e){
    if(!ingress_authority())return reject(e,503U,"remote raw ingress not qualified");
    if(!t||t->state!=REMOTE_TICKET_BODY||!t->preflight||!t->body||!ticket_identity(t,r,generation)||!ticket_live(t))
        return ticket_reject(t,e,503U,"remote body seal ownership held");
    if(atomic_load(&r->body_error))return ticket_reject(t,e,413U,"payload too large: remote YouTube request body exceeds 32 KiB");
    if(!atomic_load(&r->body_read_enabled)||!atomic_load(&r->end_confirmed)||(t->body_framing==REMOTE_FIXED&&(uint64_t)t->used!=t->content_length))
        return ticket_reject(t,e,503U,"remote complete frame proof held");
    atomic_store(&r->body_read_enabled,false);
    t->state=REMOTE_TICKET_READY;vr_error_clear(e);return 200U;
}
bool vr_remote_ingress_execute(vr_remote_ingress_ticket *t,vr_remote_ingress_worker *worker,vr_remote_ingress_reply *reply,vr_error *e){
    if(!ingress_authority()){reject(e,503U,"remote raw ingress not qualified");return false;}
    if(!reply||reply->response_json||reply->status||reply->response_length||reply->dispatch_attempted||reply->deliverable||!e){
        ticket_reject(t,e,503U,"remote dispatch requires fully empty result owner");return false;
    }
    *reply=(vr_remote_ingress_reply){0};
    if(!t||t->state!=REMOTE_TICKET_READY||!t->preflight||!t->body||!ticket_live(t)||
       atomic_load(&t->request->body_read_enabled)||!atomic_load(&t->request->end_confirmed)||atomic_load(&t->request->body_error)||
       !worker_take(worker,t->request,REMOTE_DISPATCH_WORKER)){
        ticket_reject(t,e,503U,"remote sealed worker ownership held");return false;
    }
    if(!slot_take(&t->owner->work_slots,REMOTE_WORK_SLOTS)){
        ticket_reject(t,e,503U,"remote dispatch owner capacity held");return false;
    }
    t->work_slot=true;
    if(!ticket_live(t)||atomic_load(&t->request->body_error)){
        ticket_reject(t,e,503U,"remote dispatch cancelled before reservation");return false;
    }
    t->state=REMOTE_TICKET_EXECUTED;reply->dispatch_attempted=true;
    const vr_remote_preflight_gate gate={.owned_database_validated=true,.raw_target_validated=true,.ordered_headers_validated=true};
    char *response=NULL;size_t length=0;
    /* B100 consumes/clears the one authenticated digest ticket; B143
     * commits/reads/settles or returns uncertain. No retry even on late
     * cancellation, lost response or non-success. */
    int status=vr_remote_preflight_consume(&t->preflight,&gate,(const char*)t->body,t->used,&response,&length,e);
    release_body(t);release_work(t);
    reply->status=(unsigned)status;
    bool valid=status>=200&&status<=599&&
        (status==200?(response&&length&&length<=REMOTE_REPLY_MAX):(!response&&!length));
    if(valid&&ticket_live(t)&&atomic_load(&t->request->end_confirmed)&&
       !atomic_load(&t->request->body_read_enabled)&&!atomic_load(&t->request->body_error)){
        reply->response_json=response;reply->response_length=length;reply->deliverable=true;
    }else{
        if(response){vr_crypto_clear(response,length);free(response);}
        /* Keep actual status/attempt marker, not a fabricated replacement
         * success or an instruction to repeat a committed reservation. */
        reply->deliverable=false;
    }
    return true;
}
void vr_remote_ingress_reply_clear(vr_remote_ingress_reply *reply){
    if(!reply)return;
    if(reply->response_json){vr_crypto_clear(reply->response_json,reply->response_length);free(reply->response_json);}
    *reply=(vr_remote_ingress_reply){0};
}
