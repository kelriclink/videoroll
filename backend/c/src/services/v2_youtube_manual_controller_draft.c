#define _GNU_SOURCE
#include "videoroll/v2_youtube_manual_controller_draft.h"
#include "videoroll/crypto.h"
#include "youtube_subscription_controller_common.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>
#define B244_FLAT_MAX (20U*1024U*1024U)
#define B244_RSS_MAX (2U*1024U*1024U)
struct vr_v2_manual_controller_owner {
    vr_db_pool *db;const atomic_bool *cancel;const vr_v2_manual_scan_owner *claim_owner;
    pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char decoded_id[64],source_uuid[37];
    bool authenticated_private_controller,immutable_request,isolated_synthetic_delivery,consumed;
};
struct vr_v2_manual_controller {
    const vr_v2_manual_controller_owner *owner;vr_youtube_subscription_due *claim;
    vr_db_pool *db;const atomic_bool *cancel;vr_v2_manual_state state;
    vr_v2_manual_scan_outcome claim_outcome;vr_youtube_subscription_finish_outcome finish_outcome;
    uint64_t sequence,interval;int64_t last_clock,heartbeat_at;
    char source_uuid[37];bool expected_failed_feed,finish_attempted;
    const vr_v2_manual_delivery_receipt *active_receipt;
    char *retained_report;size_t retained_length;
};
struct vr_v2_manual_delivery_receipt {
    const vr_v2_manual_controller *controller;const vr_v2_manual_controller_owner *owner;
    const atomic_bool *cancel;uint64_t sequence;char source_uuid[37];vr_youtube_subscription_phase phase;
    /* Immutable retained transfer event from individually qualified
     * producer. No constructor exists; no caller boolean can qualify it. */
    bool independently_retained_transfer,immutable_completion,body_owned;
    atomic_bool consumed;vr_source_provider_delivery delivery;
    vr_youtube_source_process *process;
    unsigned char body_sha256[32];
};
static vr_v2_manual_controller_owner *registered_owner=NULL;
static vr_v2_manual_delivery_receipt *registered_receipt=NULL;
static bool enabled(void){return false;} /* actual controller mint absent */
static bool authority(const vr_v2_manual_controller_owner *a,vr_db_pool *db,const atomic_bool *cancel){
    struct stat m,n;
    return enabled()&&a&&a==registered_owner&&a->db==db&&a->cancel==cancel&&cancel&&!atomic_load(cancel)&&a->claim_owner&&
       a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&a->authenticated_private_controller&&a->immutable_request&&a->isolated_synthetic_delivery&&
       memchr(a->decoded_id,0,sizeof(a->decoded_id))&&memchr(a->source_uuid,0,sizeof(a->source_uuid))&&
       !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
}
static bool current(const vr_v2_manual_controller *c,const atomic_bool *cancel){
    return c&&c->owner&&c->owner->consumed&&c->cancel==cancel&&authority(c->owner,c->db,cancel);
}
static vr_v2_manual_state hold(vr_v2_manual_controller *c,vr_error *e,const char *why){
    if(c)c->state=VR_V2_MANUAL_HELD;
    if(why)vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",why);return VR_V2_MANUAL_HELD;
}
int vr_v2_manual_controller_begin(vr_db_pool *db,const vr_v2_manual_controller_owner *a,
    const vr_v2_manual_scan_owner *claim_owner,const char *raw,const atomic_bool *cancel,
    vr_v2_manual_scan_outcome *outcome,vr_v2_manual_controller **out,vr_error *e){
    if(!out||*out||!outcome||*outcome!=VR_V2_SCAN_NO_ACK||!e||!authority(a,db,cancel)||a->consumed||
       a->claim_owner!=claim_owner||!raw||strnlen(raw,sizeof(a->decoded_id))==sizeof(a->decoded_id)||strcmp(raw,a->decoded_id)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"manual source controller owner not qualified");return 503;
    }
    vr_v2_manual_controller *c=calloc(1,sizeof(*c));if(!c){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"manual source controller unavailable");return 500;}
    registered_owner->consumed=true;c->owner=a;c->db=db;c->cancel=cancel;c->sequence=1;
    int status=vr_v2_youtube_manual_scan_claim_draft(db,claim_owner,raw,cancel,&c->claim_outcome,&c->claim,e);
    *outcome=c->claim_outcome;
    if(status!=200){
        if(c->claim_outcome==VR_V2_SCAN_NO_ACK&&!c->claim){free(c);return status;}
        *out=c;hold(c,e,NULL);return status;
    }
    int64_t ttl=0;
    if(c->claim_outcome!=VR_V2_SCAN_CONTINUATION_READY||!c->claim||!current(c,cancel)||
       !vr_v2_youtube_manual_scan_handoff_matches(c->claim,a->claim_owner,db,cancel,c->source_uuid,&ttl)||
       strcmp(c->source_uuid,a->source_uuid)||ttl<60||ttl>3600){
        *out=c;hold(c,e,"manual source claim handoff held");return 503;
    }
    c->interval=subscription_heartbeat_interval(ttl);
    if(!subscription_heartbeat_schedule(c->interval,&c->last_clock,&c->heartbeat_at)||!current(c,cancel)){
        *out=c;hold(c,e,"manual source heartbeat clock held");return 503;
    }
    c->state=VR_V2_MANUAL_NEEDS_FEED;*out=c;return 200;
}
vr_v2_manual_state vr_v2_manual_controller_state(const vr_v2_manual_controller *c){return enabled()&&c?c->state:VR_V2_MANUAL_HELD;}
bool vr_v2_manual_controller_view(const vr_v2_manual_controller *c,vr_v2_manual_intent *out){
    if(!c||!out||!c->claim||!current(c,c->cancel)||(c->state!=VR_V2_MANUAL_NEEDS_FEED&&c->state!=VR_V2_MANUAL_READY))return false;
    vr_v2_manual_intent v={.sequence=c->sequence,.heartbeat_interval_seconds=c->interval};
    memcpy(v.source_uuid,c->source_uuid,37U);
    if(!vr_youtube_subscription_view(c->claim,&v.source))return false;*out=v;return true;
}
bool vr_v2_manual_controller_heartbeat(vr_v2_manual_controller *c,const atomic_bool *cancel,vr_error *e){
    if(!c||!e||!c->claim||(c->state!=VR_V2_MANUAL_NEEDS_FEED&&c->state!=VR_V2_MANUAL_READY))return false;
    if(!current(c,cancel)){hold(c,e,"manual source controller interrupted");return false;}
    int64_t now=subscription_clock_ms();if(now<0||now<c->last_clock){hold(c,e,"manual source heartbeat clock held");return false;}
    c->last_clock=now;
    if(now<c->heartbeat_at)return true;
    if(!vr_youtube_subscription_renew(c->claim,cancel,e)||
       !subscription_heartbeat_schedule(c->interval,&c->last_clock,&c->heartbeat_at)||!current(c,cancel)){
        hold(c,e,"manual source heartbeat lost or uncertain");return false;
    }
    vr_error_clear(e);return true;
}
static bool receipt_exact(const vr_v2_manual_controller *c,const vr_v2_manual_delivery_receipt *r,const vr_v2_manual_intent *v){
    return r&&r==registered_receipt&&r->controller==c&&r->owner==c->owner&&r->cancel==c->cancel&&
       r->sequence==v->sequence&&r->phase==v->source.phase&&memchr(r->source_uuid,0,sizeof(r->source_uuid))&&!strcmp(r->source_uuid,v->source_uuid)&&
       r->independently_retained_transfer&&r->immutable_completion&&r->body_owned&&!atomic_load(&r->consumed)&&
       subscription_delivery_shape(r->phase,&r->delivery)&&r->delivery.body_length<=(r->phase==VR_SUB_RSS?B244_RSS_MAX:B244_FLAT_MAX);
}
vr_v2_manual_state vr_v2_manual_controller_accept(vr_v2_manual_controller *c,const vr_v2_manual_delivery_receipt *r,
    const atomic_bool *cancel,vr_source_provider_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SOURCE_PROVIDER_HELD;
    if(!c||!e||!outcome||c->state!=VR_V2_MANUAL_NEEDS_FEED)return VR_V2_MANUAL_HELD;
    vr_v2_manual_intent view;
    if(c->active_receipt||!current(c,cancel)||!vr_v2_manual_controller_view(c,&view)||!receipt_exact(c,r,&view))
        return hold(c,e,"manual source retained transfer identity held");
    /* Consume exactly one independently retained event. Copy bytes before
     * verification so the parser never observes a moving borrowed buffer. */
    c->active_receipt=r;
    if(atomic_exchange(&registered_receipt->consumed,true))return hold(c,e,"manual source transfer replay held");
    vr_source_provider_delivery input=r->delivery;
    unsigned char *bytes=NULL,empty=0,hash[32];
    if(input.body_length){
        bytes=malloc(input.body_length);if(!bytes)return hold(c,e,"manual source delivery allocation held");
        memcpy(bytes,input.body,input.body_length);input.body=bytes;
    }
    if(!vr_crypto_sha256(bytes?bytes:&empty,input.body_length,hash)||memcmp(hash,r->body_sha256,sizeof(hash))||
       !current(c,cancel)||!vr_v2_manual_controller_heartbeat(c,cancel,e)){
        free(bytes);return hold(c,e,"manual source retained transfer proof held");
    }
    vr_source_provider_feed feed={0};const char *detail=NULL;
    *outcome=subscription_fixture_decode(&input,cancel,&feed,&detail);free(bytes);
    if(!current(c,cancel)||(*outcome!=VR_SOURCE_PROVIDER_OK&&*outcome!=VR_SOURCE_PROVIDER_FAILED)){
        if(!current(c,cancel))*outcome=VR_SOURCE_PROVIDER_HELD;
        vr_source_provider_feed_clear(&feed);return hold(c,e,"manual source provider decode held");
    }
    if(!vr_v2_manual_controller_heartbeat(c,cancel,e)||!current(c,cancel)){
        *outcome=VR_SOURCE_PROVIDER_HELD;vr_source_provider_feed_clear(&feed);return hold(c,e,NULL);
    }
    bool accepted=vr_youtube_subscription_attempt(c->claim,view.source.phase,*outcome==VR_SOURCE_PROVIDER_OK,feed.items,feed.count,cancel,e);
    vr_source_provider_feed_clear(&feed);
    vr_youtube_subscription_intent after;
    if(!current(c,cancel)||!vr_youtube_subscription_view(c->claim,&after))return hold(c,e,"manual source phase readback held");
    subscription_event_state event=subscription_event_classify(view.source.phase,accepted,*outcome,after.phase,e);
    if(event==SUB_EVENT_FAILED_READY){c->expected_failed_feed=true;c->state=VR_V2_MANUAL_READY;}
    else if(event==SUB_EVENT_READY)c->state=VR_V2_MANUAL_READY;
    else if(event==SUB_EVENT_NEEDS_FEED&&c->sequence<UINT64_MAX){++c->sequence;c->state=VR_V2_MANUAL_NEEDS_FEED;}
    else return hold(c,e,accepted?"manual source phase progression held":NULL);
    c->active_receipt=NULL; /* exact phase progression proved */
    return c->state;
}
/* No process launch and no raw receipt construction. Only the completed
 * B148 handle can mint this private receipt. Transfer binds exact claim,
 * phase/sequence and cancellation before B244 consumes and decodes once. */
vr_v2_manual_state vr_v2_manual_controller_accept_process(vr_v2_manual_controller *c,
    vr_youtube_source_process **process,const atomic_bool *cancel,vr_source_provider_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SOURCE_PROVIDER_HELD;
    if(!c||!e||!outcome||!process||!*process||c->state!=VR_V2_MANUAL_NEEDS_FEED)return VR_V2_MANUAL_HELD;
    vr_v2_manual_intent view;
    if(registered_receipt||c->active_receipt||!current(c,cancel)||!vr_v2_manual_controller_view(c,&view)||
       (view.source.phase!=VR_SUB_PRIMARY&&view.source.phase!=VR_SUB_SHORTS))
        return hold(c,e,"manual source process owner held");
    vr_v2_manual_delivery_receipt *r=calloc(1,sizeof(*r));if(!r)return hold(c,e,"manual source receipt allocation held");
    if(!vr_youtube_source_process_transfer_draft(process,c->claim,view.source.phase,view.sequence,cancel,&r->process,&r->delivery,r->body_sha256,e)){
        free(r);return hold(c,e,"manual source completed process proof held");
    }
    r->controller=c;r->owner=c->owner;r->cancel=cancel;r->sequence=view.sequence;r->phase=view.source.phase;
    memcpy(r->source_uuid,view.source_uuid,37U);
    r->independently_retained_transfer=true;r->immutable_completion=true;r->body_owned=true;atomic_init(&r->consumed,false);
    registered_receipt=r;
    vr_v2_manual_state state=vr_v2_manual_controller_accept(c,r,cancel,outcome,e);
    if(state==VR_V2_MANUAL_HELD){c->active_receipt=r;return state;} /* retained process+body, no retry */
    if(!vr_youtube_source_process_clear(&r->process,e)){
        c->active_receipt=r;return hold(c,e,"manual source completed process release uncertain");
    }
    registered_receipt=NULL;free(r);return state;
}
vr_youtube_subscription_finish_outcome vr_v2_manual_controller_finish(vr_v2_manual_controller *c,
    const atomic_bool *cancel,char **report,size_t *length,vr_error *e){
    if(!c||!e||!report||*report||!length||*length||c->state!=VR_V2_MANUAL_READY||c->finish_attempted||c->active_receipt||!c->claim)return VR_SUB_FINISH_HELD;
    vr_v2_manual_intent view;
    if(!current(c,cancel)||!vr_v2_manual_controller_view(c,&view)||
       (view.source.phase!=VR_SUB_FEED_READY&&!(view.source.phase==VR_SUB_FEED_FAILED&&c->expected_failed_feed))||
       !vr_v2_manual_controller_heartbeat(c,cancel,e)){
        hold(c,e,"manual source finish held");return VR_SUB_FINISH_HELD;
    }
    c->finish_attempted=true;
    /* B130 alone owns the exact report and committed history. No local
     * synthetic report even for a successful empty feed. */
    c->finish_outcome=vr_youtube_subscription_finish_owned(c->claim,cancel,&c->retained_report,&c->retained_length,e);
    if(!current(c,cancel)||
       (c->finish_outcome==VR_SUB_FINISH_SUCCEEDED&&(c->expected_failed_feed||!c->retained_report||!c->retained_length))||
       (c->finish_outcome==VR_SUB_FINISH_FAILED&&(!c->expected_failed_feed||c->retained_report||c->retained_length))||
       (c->finish_outcome!=VR_SUB_FINISH_SUCCEEDED&&c->finish_outcome!=VR_SUB_FINISH_FAILED)){
        hold(c,e,"manual source completion uncertain; retained");return VR_SUB_FINISH_HELD;
    }
    if(c->finish_outcome==VR_SUB_FINISH_SUCCEEDED){
        *report=c->retained_report;*length=c->retained_length;c->retained_report=NULL;c->retained_length=0;c->state=VR_V2_MANUAL_COMPLETE;
    }else c->state=VR_V2_MANUAL_FAILED;
    vr_youtube_subscription_free(c->claim);c->claim=NULL;return c->finish_outcome;
}
bool vr_v2_manual_controller_release(vr_v2_manual_controller **pp){
    if(!pp||!*pp)return false;vr_v2_manual_controller *c=*pp;
    if(!current(c,c->cancel)||c->claim||c->active_receipt||c->retained_report||(c->state!=VR_V2_MANUAL_COMPLETE&&c->state!=VR_V2_MANUAL_FAILED))return false;
    free(c);*pp=NULL;return true;
}
