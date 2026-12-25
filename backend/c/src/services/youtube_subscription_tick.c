#define _POSIX_C_SOURCE 200809L
#include "videoroll/youtube_subscription_tick.h"
#include "videoroll/youtube_rss_transport.h"
#include "videoroll/download_runtime.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct vr_youtube_subscription_tick {
    vr_db_pool *database;
    vr_youtube_subscription_gate gate;
    vr_youtube_subscription_ids ids;
    vr_youtube_subscription_due *claim;
    vr_youtube_subscription_tick_state state;
    vr_youtube_subscription_tick_summary summary;
    int64_t ttl,heartbeat_at,last_clock;
    uint64_t heartbeat_interval;
    size_t current_ordinal;
    bool expected_failed_feed;
};
static bool tick_enabled(void){
#if defined(VR_YOUTUBE_SUBSCRIPTION_TICK_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_SUBSCRIPTION_TICK_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY == 1
    return true;
#else
    return false;
#endif
}
static bool gate_ok(const vr_youtube_subscription_tick_gate *g){
    return tick_enabled()&&g&&g->independently_reviewed_owned_tick&&g->source_gate.owned_database_validated&&g->source_gate.isolated_synthetic_feed;
}
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static int64_t clock_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static vr_youtube_subscription_tick_state stop(vr_youtube_subscription_tick *t,vr_youtube_subscription_tick_state state,
    vr_error *e,const char *detail){
    if(t)t->state=state;
    if(detail)vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",detail);
    return state;
}
void vr_youtube_subscription_tick_free(vr_youtube_subscription_tick *t){
    if(!t)return;
    vr_youtube_subscription_free(t->claim);vr_youtube_subscription_ids_clear(&t->ids);free(t);
}
bool vr_youtube_subscription_tick_begin(vr_db_pool *db,const vr_youtube_subscription_tick_gate *gate,
    bool source_scanner_enabled,int64_t configured_ttl,uint64_t configured_tick_seconds,
    const atomic_bool *cancel,vr_youtube_subscription_tick **out,vr_error *e){
    if(!gate_ok(gate)||!out||*out||!e||!active(cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic subscription tick gate held");return false;
    }
    if(source_scanner_enabled&&(!db||configured_ttl>3600)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic subscription tick settings held");return false;
    }
    vr_youtube_subscription_tick *t=calloc(1,sizeof(*t));if(!t){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"subscription tick owner allocation failed");return false;}
    t->database=db;t->gate=gate->source_gate;t->ttl=configured_ttl<60?60:configured_ttl;
    t->heartbeat_interval=(uint64_t)t->ttl/3U;
    if(t->heartbeat_interval<15U)t->heartbeat_interval=15U;
    if(t->heartbeat_interval>60U)t->heartbeat_interval=60U;
    t->summary.next_tick_seconds=configured_tick_seconds<15U?15U:configured_tick_seconds;
    t->state=VR_SUB_TICK_COMPLETE;
    if(source_scanner_enabled){
        /* B130 captures one complete ordered snapshot (or no IDs) and
         * checks global pause before listing. No requery/prefix replay. */
        vr_youtube_subscription_result r=vr_youtube_subscription_due_list(db,&t->gate,cancel,&t->ids,e);
        if(r!=VR_SUB_DUE_READY&&r!=VR_SUB_DUE_SKIPPED){vr_youtube_subscription_tick_free(t);return false;}
        if(!active(cancel)){vr_youtube_subscription_tick_free(t);vr_error_set(e,VR_ERROR_UNAVAILABLE,"subscription tick interrupted");return false;}
        t->summary.snapshot_count=t->ids.count;
        if(r==VR_SUB_DUE_READY&&t->ids.count)t->state=VR_SUB_TICK_NEEDS_SOURCE;
    }
    *out=t;vr_error_clear(e);return true;
}
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_get_state(const vr_youtube_subscription_tick *t){
    return tick_enabled()&&t?t->state:VR_SUB_TICK_HELD;
}
bool vr_youtube_subscription_tick_summary_read(const vr_youtube_subscription_tick *t,vr_youtube_subscription_tick_summary *out){
    if(!tick_enabled()||!t||!out)return false;
    *out=t->summary;return true;
}
static bool set_heartbeat(vr_youtube_subscription_tick *t){
    int64_t now=clock_ms();if(now<0||now<t->last_clock||now>INT64_MAX-(int64_t)t->heartbeat_interval*1000)return false;
    t->last_clock=now;t->heartbeat_at=now+(int64_t)t->heartbeat_interval*1000;return true;
}
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_claim_next(vr_youtube_subscription_tick *t,
    const atomic_bool *cancel,vr_error *e){
    if(!tick_enabled()||!t||!e||t->state!=VR_SUB_TICK_NEEDS_SOURCE||t->claim)return VR_SUB_TICK_HELD;
    if(!active(cancel))return stop(t,VR_SUB_TICK_HELD,e,"subscription tick interrupted");
    if(t->summary.visited>=t->ids.count)return stop(t,VR_SUB_TICK_COMPLETE,e,NULL);
    bool paused=false;
    /* Rust outer scan_due breaks on pause before each original ID; B130
     * claim itself additionally rechecks pause and due/lease under SQL. */
    if(!vr_download_queue_paused(t->database,&paused,e))return stop(t,VR_SUB_TICK_ERROR,e,NULL);
    if(paused){t->summary.paused=true;vr_error_clear(e);return stop(t,VR_SUB_TICK_COMPLETE,e,NULL);}
    if(!active(cancel))return stop(t,VR_SUB_TICK_HELD,e,"subscription tick interrupted");
    t->current_ordinal=t->summary.visited++;
    vr_youtube_subscription_result r=vr_youtube_subscription_due_claim(t->database,&t->gate,t->ids.ids[t->current_ordinal],
        t->ttl,cancel,&t->claim,e);
    if(r==VR_SUB_DUE_SKIPPED){
        ++t->summary.skipped;
        /* If pause raced the B130 claim's independent pause check, do not
         * walk all remaining IDs after observing that pause. */
        if(!vr_download_queue_paused(t->database,&paused,e))return stop(t,VR_SUB_TICK_ERROR,e,NULL);
        if(paused)t->summary.paused=true;
        vr_error_clear(e);
        return stop(t,paused||t->summary.visited==t->ids.count?VR_SUB_TICK_COMPLETE:VR_SUB_TICK_NEEDS_SOURCE,e,NULL);
    }
    if(r!=VR_SUB_DUE_READY||!t->claim)
        return stop(t,r==VR_SUB_DUE_HELD?VR_SUB_TICK_HELD:VR_SUB_TICK_ERROR,e,NULL);
    t->last_clock=0;t->expected_failed_feed=false;
    if(!set_heartbeat(t)||!active(cancel))return stop(t,VR_SUB_TICK_HELD,e,"subscription claim heartbeat clock held");
    vr_error_clear(e);return stop(t,VR_SUB_TICK_NEEDS_FEED,e,NULL);
}
bool vr_youtube_subscription_tick_view(const vr_youtube_subscription_tick *t,vr_youtube_subscription_tick_intent *out){
    if(!tick_enabled()||!t||!t->claim||!out||(t->state!=VR_SUB_TICK_NEEDS_FEED&&t->state!=VR_SUB_TICK_SOURCE_READY))return false;
    *out=(vr_youtube_subscription_tick_intent){.ordinal=t->current_ordinal,.heartbeat_interval_seconds=t->heartbeat_interval};
    memcpy(out->source_uuid,t->ids.ids[t->current_ordinal],sizeof(out->source_uuid));
    return vr_youtube_subscription_view(t->claim,&out->source);
}
bool vr_youtube_subscription_tick_heartbeat(vr_youtube_subscription_tick *t,const atomic_bool *cancel,vr_error *e){
    if(!tick_enabled()||!t||!e||!t->claim||(t->state!=VR_SUB_TICK_NEEDS_FEED&&t->state!=VR_SUB_TICK_SOURCE_READY))return false;
    if(!active(cancel)){stop(t,VR_SUB_TICK_HELD,e,"subscription tick interrupted");return false;}
    int64_t now=clock_ms();
    if(now<0||now<t->last_clock){stop(t,VR_SUB_TICK_HELD,e,"subscription heartbeat clock held");return false;}
    t->last_clock=now;
    if(now<t->heartbeat_at)return true;
    /* No blind expired lease renewal; B130 exact current owner and active
     * time check under SQL. Failed/uncertain heartbeat stops tick. */
    if(!vr_youtube_subscription_renew(t->claim,cancel,e)||!set_heartbeat(t)||!active(cancel)){
        stop(t,VR_SUB_TICK_HELD,e,"subscription heartbeat lost or uncertain");return false;
    }
    vr_error_clear(e);return true;
}
static bool delivery_shape(vr_youtube_subscription_phase phase,const vr_source_provider_delivery *input){
    if(!input||phase>=VR_SUB_FEED_READY||(!input->body&&input->body_length))return false;
    if(phase==VR_SUB_RSS){
        if(input->kind!=VR_SOURCE_PROVIDER_RSS||input->process_exit_code)return false;
        if(!input->transfer_completed)return !input->http_status&&!input->body&&!input->body_length;
        if(input->http_status<200U||input->http_status>599U)return false;
        return input->http_status<300U||(!input->body&&!input->body_length);
    }
    if(input->kind!=VR_SOURCE_PROVIDER_FLAT||input->http_status)return false;
    if(!input->transfer_completed)return !input->process_exit_code&&!input->body&&!input->body_length;
    return input->process_exit_code>=0&&input->process_exit_code<=255;
}
static vr_youtube_subscription_tick_state after_event(vr_youtube_subscription_tick *t,
    vr_youtube_subscription_phase phase,bool accepted,vr_source_provider_outcome provider,vr_error *e){
    vr_youtube_subscription_intent current;
    if(!vr_youtube_subscription_view(t->claim,&current))return stop(t,VR_SUB_TICK_HELD,e,"subscription phase readback held");
    if(!accepted){
        /* B130 returns false for normal all-attempts failure; distinguish
         * from lease/DB/assembly disagreement without inventing a receipt. */
        if(phase==VR_SUB_RSS&&provider==VR_SOURCE_PROVIDER_FAILED&&current.phase==VR_SUB_FEED_FAILED&&
           e->code==VR_ERROR_UNAVAILABLE&&!strcmp(e->message,"all YouTube feed fetch attempts failed")){
            t->expected_failed_feed=true;return stop(t,VR_SUB_TICK_SOURCE_READY,e,NULL);
        }
        return stop(t,VR_SUB_TICK_HELD,e,NULL);
    }
    if(current.phase==VR_SUB_FEED_READY)return stop(t,VR_SUB_TICK_SOURCE_READY,e,NULL);
    if((phase==VR_SUB_PRIMARY&&(current.phase==VR_SUB_SHORTS||current.phase==VR_SUB_RSS))||
       (phase==VR_SUB_SHORTS&&current.phase==VR_SUB_RSS))return stop(t,VR_SUB_TICK_NEEDS_FEED,e,NULL);
    return stop(t,VR_SUB_TICK_HELD,e,"subscription phase progression held");
}
vr_youtube_subscription_tick_state vr_youtube_subscription_tick_accept(vr_youtube_subscription_tick *t,
    size_t ordinal,const char *source_uuid,vr_youtube_subscription_phase phase,const vr_source_provider_delivery *input,
    const atomic_bool *cancel,vr_source_provider_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SOURCE_PROVIDER_HELD;
    if(!tick_enabled()||!t||!e||!outcome||t->state!=VR_SUB_TICK_NEEDS_FEED)return VR_SUB_TICK_HELD;
    vr_youtube_subscription_tick_intent v;
    if(!source_uuid||strnlen(source_uuid,37U)!=36U||!vr_youtube_subscription_tick_view(t,&v)||
       ordinal!=v.ordinal||strcmp(source_uuid,v.source_uuid)||phase!=v.source.phase||!delivery_shape(phase,input))
        return stop(t,VR_SUB_TICK_HELD,e,"synthetic subscription delivery identity held");
    if(!vr_youtube_subscription_tick_heartbeat(t,cancel,e))return VR_SUB_TICK_HELD;
    vr_source_provider_feed feed={0};const char *detail=NULL;
    *outcome=vr_source_provider_decode(input,NULL,cancel,&feed,&detail);
    if(*outcome==VR_SOURCE_PROVIDER_OK){
        /* Do not create real provider IDs in the synthetic scheduler.
         * Invalid ordinary original video rows were already skipped by
         * B136; any retained real-looking ID holds the entire tick. */
        for(size_t i=0;i<feed.count;i++)if(memcmp(feed.items[i].id,"fixture",7U)){*outcome=VR_SOURCE_PROVIDER_HELD;break;}
    }
    if(!active(cancel)||(*outcome!=VR_SOURCE_PROVIDER_OK&&*outcome!=VR_SOURCE_PROVIDER_FAILED)){
        if(!active(cancel))*outcome=VR_SOURCE_PROVIDER_HELD;
        vr_source_provider_feed_clear(&feed);return stop(t,VR_SUB_TICK_HELD,e,"synthetic subscription provider decode held");
    }
    /* Whole parse can take time; renew/check again before any B130 DB
     * effect, never rely on the pre-parse heartbeat alone. */
    if(!vr_youtube_subscription_tick_heartbeat(t,cancel,e)){
        *outcome=VR_SOURCE_PROVIDER_HELD;vr_source_provider_feed_clear(&feed);return VR_SUB_TICK_HELD;
    }
    bool accepted=vr_youtube_subscription_attempt(t->claim,phase,*outcome==VR_SOURCE_PROVIDER_OK,
        feed.items,feed.count,cancel,e);
    vr_source_provider_feed_clear(&feed);
    return after_event(t,phase,accepted,*outcome,e);
}
/* Independent real/native authority absent. B148 has a separate hard
 * false one-shot executable proof; no process launch call exists here.
 * B153 has distinct absent RSS owner. Native authority would need an
 * independent synthetic marker-delivery proof before calling B153 here.
 * No caller macro/flags enable either. */
static bool native_transport_authority(void){return false;}
bool vr_youtube_subscription_tick_native_step(vr_youtube_subscription_tick *t,const atomic_bool *cancel,vr_error *e){
    if(!tick_enabled()||!native_transport_authority()){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native subscription transport held");return false;
    }
    vr_youtube_subscription_tick_intent v;
    if(!t||!e||t->state!=VR_SUB_TICK_NEEDS_FEED||!vr_youtube_subscription_tick_view(t,&v))return false;
    if(v.source.phase!=VR_SUB_RSS){
        stop(t,VR_SUB_TICK_HELD,e,"B148 flat subprocess one-shot execution proof held");return false;
    }
    if(!vr_youtube_subscription_tick_heartbeat(t,cancel,e))return false;
    vr_source_provider_outcome outcome=VR_SOURCE_PROVIDER_HELD;
    bool accepted=vr_youtube_source_rss_execute_draft(t->claim,cancel,&outcome,e);
    vr_youtube_subscription_tick_state state=after_event(t,v.source.phase,accepted,outcome,e);
    return state==VR_SUB_TICK_SOURCE_READY||state==VR_SUB_TICK_NEEDS_FEED;
}
vr_youtube_subscription_finish_outcome vr_youtube_subscription_tick_finish(vr_youtube_subscription_tick *t,
    const atomic_bool *cancel,char **report,size_t *length,vr_error *e){
    if(!tick_enabled()||!t||!e||!report||*report||!length||t->state!=VR_SUB_TICK_SOURCE_READY||!t->claim)return VR_SUB_FINISH_HELD;
    *length=0;vr_youtube_subscription_tick_intent view;
    if(!vr_youtube_subscription_tick_view(t,&view)||
       (view.source.phase!=VR_SUB_FEED_READY&&!(view.source.phase==VR_SUB_FEED_FAILED&&t->expected_failed_feed))){
        stop(t,VR_SUB_TICK_HELD,e,"subscription finish phase held");return VR_SUB_FINISH_HELD;
    }
    if(!vr_youtube_subscription_tick_heartbeat(t,cancel,e))return VR_SUB_FINISH_HELD;
    vr_youtube_subscription_finish_outcome outcome=vr_youtube_subscription_finish_owned(t->claim,cancel,report,length,e);
    if(outcome==VR_SUB_FINISH_HELD){
        stop(t,VR_SUB_TICK_HELD,e,NULL);return outcome; /* owner retained until free, no blind retry */
    }
    if(outcome==VR_SUB_FINISH_SUCCEEDED)++t->summary.source_scans_completed;
    else ++t->summary.settled_failures;
    vr_youtube_subscription_free(t->claim);t->claim=NULL;t->expected_failed_feed=false;
    /* Ordinary recorded failure continues original ordered tick. The
     * successful count follows Rust Ok(report), not history success flag:
     * B130 may keep a task and record enqueue failure while returning Ok. */
    t->state=t->summary.visited>=t->ids.count?VR_SUB_TICK_COMPLETE:VR_SUB_TICK_NEEDS_SOURCE;
    return outcome;
}
