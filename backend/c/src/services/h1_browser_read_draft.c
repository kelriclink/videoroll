#define _POSIX_C_SOURCE 200809L
#include "videoroll/h1_browser_read_draft.h"
#include "videoroll/auth.h"
#include "videoroll/config.h"
#include "videoroll/crypto.h"
#include "videoroll/db.h"
#include "videoroll/desktop_grants_policy.h"
#include "videoroll/management.h"
#include <event2/buffer.h>
#include <event2/http.h>
#include <event2/keyvalq_struct.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HEADER_COUNT 64U
#define HEADER_FIELD 8192U
#define HEADER_TOTAL 65536U
#define AUTH_FIELD 4096U
#define WORK_LIMIT 16U
typedef struct {const char *bytes;size_t length;} span;
typedef struct {span name,value;} occurrence;
typedef struct {
    vr_db_pool *db;
    const vr_config *config;
    atomic_bool stopping;
    atomic_uint active_workers;
} read_owner;
static unsigned char capture_marker,worker_marker; /* private, no issuer */
struct vr_h1_read_capture {
    const unsigned char *marker;
    read_owner *owner;
    struct evhttp_request *request;
    struct evhttp_connection *connection;
    uint64_t generation;
    unsigned char identity[32];
    span method,target;
    const occurrence *ordered_headers;
    size_t header_count;
    /* Independent length-aware complete raw H1 capture before normalization,
     * bodyless frame proof and exclusive request/loop/owner lifetime.
     * Not values supplied by client, proxy header or by evhttp itself. */
    bool raw_h1_proved,ordered_headers_proved,bodyless_frame_proved,loop_lease;
    atomic_bool consumed,canceled;
};
struct vr_h1_read_worker {
    const unsigned char *marker;
    read_owner *owner;
    const vr_h1_read_capture *capture;
    uint64_t generation;
    unsigned char identity[32];
    atomic_bool consumed;
};
struct vr_h1_read_ticket {
    const vr_h1_read_capture *capture;
    read_owner *owner;
    vr_db_pool *db;
    const vr_config *config;
    struct evhttp_request *request_identity; /* compare pointer ONLY off loop */
    struct evhttp_connection *connection_identity;
    uint64_t generation;
    unsigned char identity[32];
    int64_t deadline;
    size_t method_length,target_length;
    char method[5],target[VR_SUBTITLE_GATEWAY_TARGET_CAP+1U];
    char candidate[AUTH_FIELD],cookie[AUTH_FIELD];
};
static bool ingress_authority(void){return false;}
static unsigned fail(vr_error *e,unsigned status,const char *detail){
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",detail);return status;
}
static bool live_clock(int64_t deadline){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return false;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000<deadline;
}
static bool nonzero_identity(const unsigned char id[32]){
    unsigned char any=0;for(size_t i=0;i<32U;i++)any|=id[i];return any!=0;
}
static bool capture_live(const vr_h1_read_capture *c){
    return c&&c->marker==&capture_marker&&c->owner&&c->owner->db&&c->owner->config&&
        c->request&&c->connection&&c->generation&&nonzero_identity(c->identity)&&
        c->raw_h1_proved&&c->ordered_headers_proved&&c->bodyless_frame_proved&&c->loop_lease&&
        !atomic_load(&c->owner->stopping)&&!atomic_load(&c->canceled);
}
static bool exact(span s,const char *text){
    size_t n=strlen(text);return s.bytes&&s.length==n&&!memcmp(s.bytes,text,n);
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+32U):c;}
static bool iequal(span s,const char *text){
    size_t n=strlen(text);if(!s.bytes||s.length!=n)return false;
    for(size_t i=0;i<n;i++)if(lower((unsigned char)s.bytes[i])!=(unsigned char)text[i])return false;
    return true;
}
static bool tchar(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
        c==96U||(c&&strchr("!#$%&'*+-.^_|~",(int)c)!=NULL);
}
static bool wire_header(occurrence h){
    if(!h.name.bytes||!h.value.bytes||!h.name.length||h.name.length>HEADER_FIELD||h.value.length>HEADER_FIELD)return false;
    for(size_t i=0;i<h.name.length;i++)if(!tchar((unsigned char)h.name.bytes[i]))return false;
    /* Narrow ordinary ASCII HeaderValue subset; reject controls/obs-text. */
    for(size_t i=0;i<h.value.length;i++){
        unsigned char c=(unsigned char)h.value.bytes[i];if(c!='\t'&&(c<32U||c>=127U))return false;
    }
    return true;
}
static bool same_c_string(const char *parsed,span raw,size_t cap){
    return parsed&&raw.bytes&&raw.length<=cap&&strnlen(parsed,cap+1U)==raw.length&&
        !memcmp(parsed,raw.bytes,raw.length);
}
static bool safe_target(span s){
    if(!s.bytes||s.length<2U||s.length>VR_SUBTITLE_GATEWAY_TARGET_CAP||
       s.bytes[0]!='/'||s.bytes[1]=='/')return false;
    for(size_t i=0;i<s.length;i++){
        unsigned char c=(unsigned char)s.bytes[i];if(c<=32U||c>=127U||c=='#'||c=='\\')return false;
    }
    return true;
}
static bool secret_copy(char out[AUTH_FIELD],span v){
    if(v.length>=AUTH_FIELD)return false;
    if(v.length)memcpy(out,v.bytes,v.length);out[v.length]=0;return true;
}
/* Compare exact parsed sequence against independently captured raw target
 * and original normalized HeaderValues. Equality is additional evidence,
 * NEVER the source of raw authenticity. */
static bool compare_request(struct evhttp_request *req,const vr_h1_read_capture *c,vr_h1_read_ticket *t){
    enum evhttp_cmd_type type=evhttp_request_get_command(req);
    if(!((type==EVHTTP_REQ_GET&&exact(c->method,"GET"))||
         (type==EVHTTP_REQ_HEAD&&exact(c->method,"HEAD")))||
       !safe_target(c->target)||!same_c_string(evhttp_request_get_uri(req),c->target,VR_SUBTITLE_GATEWAY_TARGET_CAP)||
       evhttp_request_get_connection(req)!=c->connection||c->header_count>HEADER_COUNT||
       (c->header_count&&!c->ordered_headers))return false;
    struct evbuffer *body=evhttp_request_get_input_buffer(req);
    if(!body||evbuffer_get_length(body)!=0U)return false;
    struct evkeyvalq *headers=evhttp_request_get_input_headers(req);
    if(!headers)return false;
    struct evkeyval *h=headers->tqh_first;
    span token={0},authorization={0},cookie={0};size_t total=0;
    unsigned hosts=0,cl=0,connections=0,tokens=0,auths=0,cookies=0;
    for(size_t i=0;i<c->header_count;i++){
        occurrence original=c->ordered_headers[i];
        if(!h||!wire_header(original)||original.name.length>HEADER_TOTAL-total||
           original.value.length>HEADER_TOTAL-total-original.name.length||
           !same_c_string(h->key,original.name,HEADER_FIELD)||!same_c_string(h->value,original.value,HEADER_FIELD))return false;
        total+=original.name.length+original.value.length;
        span name=original.name,value=original.value;
        if(iequal(name,"host")){if(++hosts!=1U||!value.length)return false;}
        else if(iequal(name,"content-length")){if(++cl!=1U||!exact(value,"0"))return false;}
        else if(iequal(name,"transfer-encoding")||iequal(name,"upgrade")||iequal(name,"expect")||
                iequal(name,"trailer")||iequal(name,"proxy-connection"))return false;
        else if(iequal(name,"connection")){
            if(++connections!=1U||(!iequal(value,"close")&&!iequal(value,"keep-alive")))return false;
        }else if(iequal(name,"x-videoroll-v2-internal-token")){
            if(++tokens!=1U)return false;token=value;
        }else if(iequal(name,"authorization")){
            if(++auths!=1U)return false;authorization=value;
        }else if(iequal(name,"cookie")){
            if(++cookies!=1U)return false;cookie=value;
        }
        h=h->next.tqe_next;
    }
    if(h||hosts!=1U)return false;
    /* Original outer precedence, presence not nonempty. */
    if(!secret_copy(t->candidate,tokens?token:authorization)||!secret_copy(t->cookie,cookie))return false;
    memcpy(t->method,c->method.bytes,c->method.length);t->method_length=c->method.length;
    memcpy(t->target,c->target.bytes,c->target.length);t->target_length=c->target.length;
    return true;
}
void vr_h1_read_discard(vr_h1_read_ticket **owned){
    if(owned&&*owned){vr_h1_read_ticket *t=*owned;*owned=NULL;vr_crypto_clear(t,sizeof(*t));free(t);}
}
static bool ticket_live(const vr_h1_read_ticket *t){
    const vr_h1_read_capture *c=t?t->capture:NULL;
    return capture_live(c)&&c->owner==t->owner&&t->owner->db==t->db&&t->owner->config==t->config&&
        c->request==t->request_identity&&c->connection==t->connection_identity&&c->generation==t->generation&&
        vr_crypto_constant_time_equal(c->identity,t->identity,32U)&&atomic_load(&c->consumed)&&live_clock(t->deadline);
}
unsigned vr_h1_read_observe(struct evhttp_request *req,vr_h1_read_capture *c,int64_t deadline,
    vr_h1_read_ticket **out,vr_error *e){
    if(!out||*out)return fail(e,409U,"H1 read capture output already owned");
    if(!ingress_authority())return fail(e,501U,"raw H1 read capture not qualified");
    if(!capture_live(c)||!req||req!=c->request||!live_clock(deadline))
        return fail(e,503U,"raw H1 capture owner held");
    if(atomic_exchange(&c->consumed,true))return fail(e,409U,"raw H1 capture already consumed");
    vr_h1_read_ticket *t=calloc(1,sizeof(*t));if(!t)return fail(e,500U,"raw H1 capture unavailable");
    t->capture=c;t->owner=c->owner;t->db=c->owner->db;t->config=c->owner->config;
    t->request_identity=req;t->connection_identity=c->connection;t->generation=c->generation;t->deadline=deadline;
    memcpy(t->identity,c->identity,sizeof(t->identity));
    if(!compare_request(req,c,t)||!ticket_live(t)){
        vr_h1_read_discard(&t);return fail(e,503U,"raw H1 parsed observation held");
    }
    *out=t;return 100U; /* internal ticket acceptance, no HTTP response */
}

static bool token_valid(const vr_h1_read_ticket *t){
    const char *expected=t->config->internal_token,*candidate=t->candidate;
    if(!expected)return false;
    size_t n=strnlen(expected,AUTH_FIELD);if(!n||n>=AUTH_FIELD)return false;
    if(!strncmp(candidate,"Bearer ",7U))candidate+=7U;
    return strlen(candidate)==n&&vr_crypto_constant_time_equal((const unsigned char*)expected,
        (const unsigned char*)candidate,n);
}
static bool ordinary_cookie(vr_desktop_span value){
    /* Hold alternate lexical expiry, padded MAC, invisible/noncanonical
     * spellings. B93 first eligible selection, then no later fallback. */
    if(!value.data||!value.length||value.length>=2048U)return false;
    const char *a=value.data,*end=a+value.length,*dot=memchr(a,'.',value.length);
    if(!dot||dot==a||dot+1>=end)return false;
    const char *second=memchr(dot+1,'.',(size_t)(end-dot-1));
    if(!second||second==dot+1||end-second-1!=43||dot[1]<'1'||dot[1]>'9')return false;
    int64_t expiry=0;
    for(const char *p=dot+1;p<second;p++){
        if(*p<'0'||*p>'9')return false;
        int d=*p-'0';if(expiry>(INT64_MAX-d)/10)return false;
        expiry=expiry*10+d;
    }
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for(const char *p=second+1;p<end;p++)if(!*p||!strchr(alphabet,*p))return false;
    const char *last=strchr(alphabet,end[-1]);return last&&((size_t)(last-alphabet)&3U)==0U;
}
static bool unicode_nonblank(const char *s,size_t cap){
    if(!s)return false;
    size_t n=strnlen(s,cap+1U),start=0,len=0;
    return n<=cap&&vr_management_trim_unicode_space(s,n,&start,&len)&&len!=0;
}
static bool cookie_valid(vr_h1_read_ticket *t,vr_error *e){
    vr_desktop_span raw={t->cookie,strlen(t->cookie)},selected={0};
    char canonical[AUTH_FIELD]={0},hash[512]={0};
    static const char prefix[]="videoroll_admin_device=";
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;bool ok=false;
    if(!unicode_nonblank(t->config->legacy_internal_secret,8192U)||
       !vr_desktop_cookie_extract(&raw,1U,&selected)||!ordinary_cookie(selected)||!ticket_live(t))goto done;
    memcpy(canonical,prefix,sizeof(prefix)-1U);memcpy(canonical+sizeof(prefix)-1U,selected.data,selected.length);
    if(!vr_db_transaction_begin(t->db,&tx,e)||!vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&row,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN jsonb_typeof(value_json->'password_hash')='string' AND octet_length(value_json->>'password_hash')<512 THEN value_json->>'password_hash' END FROM app_settings WHERE key='admin.auth'",0,NULL,&row,e))goto done;
    if(vr_db_result_rows(row)!=1U)goto done;
    size_t n=0;const char *s=vr_db_result_value(row,0,0,&n);
    if(!s||n>=sizeof(hash)||memchr(s,0,n))goto done;
    memcpy(hash,s,n);
    ok=ticket_live(t)&&unicode_nonblank(hash,sizeof(hash)-1U)&&
        vr_auth_admin_cookie_valid(t->config->legacy_internal_secret,hash,canonical);
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    vr_crypto_clear(hash,sizeof(hash));vr_crypto_clear(canonical,sizeof(canonical));return ok;
}
static bool take_worker(vr_h1_read_ticket *t,vr_h1_read_worker *w){
    if(!w||w->marker!=&worker_marker||w->owner!=t->owner||w->capture!=t->capture||
       w->generation!=t->generation||!vr_crypto_constant_time_equal(w->identity,t->identity,32U))return false;
    return !atomic_exchange(&w->consumed,true);
}
static bool work_slot(read_owner *o){
    unsigned n=atomic_load(&o->active_workers);
    while(n<WORK_LIMIT)if(atomic_compare_exchange_weak(&o->active_workers,&n,n+1U))return true;
    return false;
}
void vr_h1_read_result_clear(vr_h1_read_result *r){if(r)vr_crypto_clear(r,sizeof(*r));}
bool vr_h1_read_classify(vr_h1_read_ticket **owned,vr_h1_read_worker *w,vr_h1_read_result *out,vr_error *e){
    if(!ingress_authority()){fail(e,501U,"raw H1 worker not qualified");return false;}
    if(!owned||!*owned||!out||!e||out->handled||out->auth_attempted||out->authenticated||
       out->status||out->target_length||out->method_length||out->plan.decision)return false;
    vr_h1_read_ticket *t=*owned;
    if(!ticket_live(t)||!take_worker(t,w))return false; /* wrong worker cannot consume */
    *owned=NULL;out->handled=true;out->status=503U;
    if(!work_slot(t->owner)){vr_h1_read_discard(&t);return false;}
    if(ticket_live(t)){
        out->auth_attempted=true;
        bool authorized=token_valid(t)||cookie_valid(t,e);
        if(ticket_live(t)){
            if(!authorized)out->status=401U;
            else{
                out->authenticated=true;
                memcpy(out->method,t->method,t->method_length+1U);out->method_length=t->method_length;
                memcpy(out->raw_target,t->target,t->target_length+1U);out->target_length=t->target_length;
                const vr_browser_gateway_proof proof={.trusted_complete_raw_target=true,.browser_authenticated=true};
                out->plan=vr_browser_gateway_classify(&proof,out->method,out->method_length,out->raw_target,out->target_length);
                out->status=out->plan.status; /* intent, not HTTP dispatch or success */
            }
        }
    }
    atomic_fetch_sub(&t->owner->active_workers,1U);vr_h1_read_discard(&t);vr_error_clear(e);
    return out->status!=503U;
}
