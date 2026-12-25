#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_ingress_draft.h"
#include "videoroll/egress_fetch_lifecycle.h"
#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include "videoroll/config.h"
#include "yyjson.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BODY_MAX 32768U
#define HEADER_MAX 4096U
#define RESPONSE_MAX (4U*1024U*1024U)
#define BODY_SLOTS 40U
#define WORK_SLOTS 40U
typedef struct {
    const unsigned char *authority;
    const vr_config *config; /* only an independently qualified standalone config */
    atomic_uint body_slots,work_slots;
    atomic_bool stopping;
} ingress_owner;
typedef struct {const char *bytes;size_t length;} span;
typedef enum {FRAMING_FIXED=1,FRAMING_STREAM=2} framing_kind;
static unsigned char qualified_listener_authority; /* private TU identity, no constructor */
struct vr_egress_listener_request {
    const unsigned char *authority;
    ingress_owner *owner;
    uint64_t request_generation;
    span method,raw_target,token;
    unsigned token_count;
    framing_kind framing;
    uint64_t content_length;
    atomic_bool claimed,end_confirmed,cancel;
};
typedef enum {TICKET_BODY,TICKET_READY,TICKET_EXECUTED,TICKET_FAILED} ticket_phase;
struct vr_egress_ingress_ticket {
    vr_egress_listener_request *request;
    ingress_owner *owner;
    uint64_t generation;
    int64_t deadline;
    unsigned char *body;
    size_t used;
    ticket_phase phase;
    bool body_slot,work_slot;
};
/* Normal and even optional draft builds remain held. No repository target
 * or caller can turn this into a network authority. */
static bool ingress_authority(void){return false;}
static bool reject(vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(e)*e=(vr_egress_fetch_error){status,detail};
    return false;
}
static int64_t clock_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_nsec<0||
       t.tv_nsec>=1000000000L||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+(int64_t)(t.tv_nsec/1000000L);
}
static bool take_slot(atomic_uint *slot,unsigned limit){
    unsigned prior=atomic_load(slot);
    while(prior<limit){
        if(atomic_compare_exchange_weak(slot,&prior,prior+1U))return true;
    }
    return false;
}
static void release_body(vr_egress_ingress_ticket *t){
    if(t->body){vr_crypto_clear(t->body,BODY_MAX);free(t->body);t->body=NULL;}
    t->used=0;
    if(t->body_slot){atomic_fetch_sub(&t->owner->body_slots,1U);t->body_slot=false;}
}
void vr_egress_ingress_ticket_free(vr_egress_ingress_ticket *t){
    if(!t)return;
    release_body(t);
    if(t->work_slot){atomic_fetch_sub(&t->owner->work_slots,1U);t->work_slot=false;}
    vr_crypto_clear(t,sizeof(*t));free(t);
}
void vr_egress_ingress_reply_clear(vr_egress_ingress_reply *r){
    if(!r)return;
    if(r->body){vr_crypto_clear(r->body,r->length);free(r->body);}
    memset(r,0,sizeof(*r));
}
static bool owner_valid(const vr_egress_listener_request *r){
    return r&&r->authority==&qualified_listener_authority&&r->owner&&
      r->owner->authority==&qualified_listener_authority&&r->owner->config&&r->request_generation!=0U;
}
/* Raw literal origin-form /fetch; ignore only literal query as Rust Uri.path.
 * No percent decoding, normalized path, client raw-target header or alias. */
static bool canonical_route(const vr_egress_listener_request *r){
    if(!r->method.bytes||r->method.length!=4U||memcmp(r->method.bytes,"POST",4U)||
       !r->raw_target.bytes||r->raw_target.length<6U||r->raw_target.length>4096U||
       memcmp(r->raw_target.bytes,"/fetch",6U)||
       (r->raw_target.length>6U&&r->raw_target.bytes[6U]!='?'))return false;
    for(size_t i=0;i<r->raw_target.length;i++){
        unsigned char ch=(unsigned char)r->raw_target.bytes[i];
        if(ch<=32U||ch>=127U||ch=='#'||ch=='\\')return false;
    }
    return true;
}
static bool ordered_auth(const vr_egress_listener_request *r,vr_egress_fetch_error *e){
    if(r->token_count==0U)return reject(e,401U,"internal service credentials required");
    if(r->token_count!=1U||!r->token.bytes||!r->token.length||r->token.length>=HEADER_MAX)
        return reject(e,403U,"invalid internal service credentials");
    for(size_t i=0;i<r->token.length;i++){
        unsigned char ch=(unsigned char)r->token.bytes[i];
        if((ch<32U&&ch!=9U)||ch>=127U)return reject(e,403U,"invalid internal service credentials");
    }
    const char *p=r->token.bytes;size_t n=r->token.length;
    while(n&&(*p==' '||*p=='\t')){++p;--n;}
    while(n&&(p[n-1U]==' '||p[n-1U]=='\t'))--n;
    char expected[68]={0};vr_error ignored;
    bool ok=vr_auth_internal_service_token(r->owner->config,expected,sizeof(expected),&ignored)&&
      n==67U&&vr_crypto_constant_time_equal((const unsigned char *)p,(const unsigned char *)expected,n);
    vr_crypto_clear(expected,sizeof(expected));
    return ok||reject(e,403U,"invalid internal service credentials");
}
static bool ticket_fail(vr_egress_ingress_ticket *t,vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(t){t->phase=TICKET_FAILED;release_body(t);}
    return reject(e,status,detail);
}
static bool ticket_live(vr_egress_ingress_ticket *t,vr_egress_fetch_error *e,bool body_deadline){
    if(!t||!owner_valid(t->request)||t->owner!=t->request->owner||
       t->generation!=t->request->request_generation||atomic_load(&t->request->cancel)||
       atomic_load(&t->owner->stopping))
        return ticket_fail(t,e,502U,"egress fetch failed");
    if(body_deadline){
        int64_t now=clock_ms();
        if(now<0||now>=t->deadline)
            return ticket_fail(t,e,408U,"egress request body deadline exceeded");
    }
    return true;
}
bool vr_egress_ingress_open(vr_egress_listener_request *r,vr_egress_ingress_ticket **out,vr_egress_fetch_error *e){
    if(!out||*out)return reject(e,500U,"egress fetch failed");
    if(!ingress_authority())return reject(e,501U,"C egress ingress is not qualified");
    if(!owner_valid(r)||atomic_load(&r->owner->stopping)||atomic_load(&r->cancel))
        return reject(e,501U,"C egress listener owner is not qualified");
    if(!canonical_route(r))return reject(e,404U,"not found");
    bool unused=false;
    if(!atomic_compare_exchange_strong(&r->claimed,&unused,true))
        return reject(e,501U,"C egress ingress request already consumed");
    /* Original Rust EgressState.check happens BEFORE body deadline/size or
     * extractor. A duplicate header conservatively refuses rather than
     * assuming an indistinguishable normalized LWS value. */
    if(!ordered_auth(r,e))return false;
    int64_t now=clock_ms();
    if(now<0||now>INT64_MAX-10000)return reject(e,502U,"egress fetch failed");
    /* Frame parser ownership is not supplied here. Its future unique
     * evidence must prove no conflicting length/TE, dechunking, complete
     * raw body order and no cross-request pipelining or stream confusion. */
    if(r->framing!=FRAMING_FIXED&&r->framing!=FRAMING_STREAM)
        return reject(e,501U,"C egress request framing is not qualified");
    if(r->framing==FRAMING_FIXED&&r->content_length>BODY_MAX)
        return reject(e,413U,"egress request body is too large");
    if(!take_slot(&r->owner->body_slots,BODY_SLOTS))
        return reject(e,503U,"egress body admission busy");
    vr_egress_ingress_ticket *t=calloc(1,sizeof(*t));
    if(!t){atomic_fetch_sub(&r->owner->body_slots,1U);return reject(e,502U,"egress fetch failed");}
    t->body_slot=true;t->owner=r->owner;t->request=r;t->generation=r->request_generation;
    t->deadline=now+10000;t->phase=TICKET_BODY;t->body=calloc(BODY_MAX,1U);
    if(!t->body){vr_egress_ingress_ticket_free(t);return reject(e,502U,"egress fetch failed");}
    *out=t;return true;
}
bool vr_egress_ingress_feed(vr_egress_ingress_ticket *t,const unsigned char *p,size_t n,vr_egress_fetch_error *e){
    if(!t||t->phase!=TICKET_BODY)return reject(e,501U,"C egress body ticket not qualified");
    if(!ticket_live(t,e,true))return false;
    if((n&&!p)||atomic_load(&t->request->end_confirmed))
        return ticket_fail(t,e,501U,"C egress body framing is not qualified");
    if(n>BODY_MAX-t->used)return ticket_fail(t,e,413U,"egress request body is too large");
    if(t->request->framing==FRAMING_FIXED&&
       (t->used>t->request->content_length||n>t->request->content_length-t->used))
        return ticket_fail(t,e,501U,"C egress body framing is not qualified");
    if(n)memcpy(t->body+t->used,p,n);
    t->used+=n;
    return true;
}
bool vr_egress_ingress_seal(vr_egress_ingress_ticket *t,vr_egress_fetch_error *e){
    if(!t||t->phase!=TICKET_BODY)return reject(e,501U,"C egress body ticket not qualified");
    if(!ticket_live(t,e,true))return false;
    if(!atomic_load(&t->request->end_confirmed)||
       (t->request->framing==FRAMING_FIXED&&t->used!=t->request->content_length))
        return ticket_fail(t,e,501U,"C egress body framing is not qualified");
    /* Extra bounded worker admission, not a substitute for the original
     * fetch/DNS permits in B126's private transport owner. */
    if(!take_slot(&t->owner->work_slots,WORK_SLOTS))
        return ticket_fail(t,e,503U,"egress worker admission busy");
    t->work_slot=true;t->phase=TICKET_READY;return true;
}
static bool checked_response(char *raw,vr_egress_ingress_reply *out,vr_egress_fetch_error *e){
    size_t n=raw?strnlen(raw,RESPONSE_MAX+1U):0U;
    yyjson_doc *doc=n&&n<=RESPONSE_MAX?yyjson_read(raw,n,0):NULL;
    yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
    yyjson_val *status=yyjson_obj_get(root,"status"),*r=yyjson_obj_get(root,"response");
    yyjson_val *code=yyjson_obj_get(r,"status_code"),*headers=yyjson_obj_get(r,"headers"),
      *body=yyjson_obj_get(r,"body_base64"),*url=yyjson_obj_get(r,"url"),*truncated=yyjson_obj_get(r,"truncated");
    bool ok=yyjson_is_obj(root)&&yyjson_obj_size(root)==2U&&yyjson_is_uint(status)&&yyjson_get_uint(status)==200U&&
        yyjson_is_obj(r)&&yyjson_obj_size(r)==5U&&yyjson_is_uint(code)&&yyjson_get_uint(code)>=200U&&yyjson_get_uint(code)<=599U&&
        yyjson_is_obj(headers)&&yyjson_is_str(body)&&yyjson_get_len(body)<=2666668U&&
        yyjson_is_str(url)&&yyjson_get_len(url)>0U&&yyjson_get_len(url)<=4096U&&yyjson_is_bool(truncated);
    if(ok){
        out->body=yyjson_val_write(r,0,&out->length);
        ok=out->body&&out->length<=RESPONSE_MAX;
        if(ok)out->status=200U;
    }
    yyjson_doc_free(doc);
    if(raw){vr_crypto_clear(raw,n);free(raw);}
    if(!ok){vr_egress_ingress_reply_clear(out);return reject(e,502U,"egress fetch failed");}
    return true;
}
bool vr_egress_ingress_execute(vr_egress_ingress_ticket *t,vr_egress_ingress_reply *out,vr_egress_fetch_error *e){
    if(!out||out->body)return reject(e,500U,"egress fetch failed");
    *out=(vr_egress_ingress_reply){0};
    if(!t||t->phase!=TICKET_READY||!t->work_slot)return reject(e,501U,"C egress worker ticket not qualified");
    if(!ticket_live(t,e,false))return false;
    t->phase=TICKET_EXECUTED; /* worker has exclusive ownership; never retry */
    char *raw=NULL;
    bool ok=vr_egress_fetch_execute_draft((const char *)t->body,t->used,&t->request->cancel,&raw,e);
    release_body(t);
    if(!ok||!ticket_live(t,e,false)){
        if(raw){vr_crypto_clear(raw,strnlen(raw,RESPONSE_MAX+1U));free(raw);}
        return false;
    }
    return checked_response(raw,out,e);
}
