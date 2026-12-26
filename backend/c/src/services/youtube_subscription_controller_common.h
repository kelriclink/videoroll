#ifndef VR_SUB_CONTROLLER_COMMON_H
#define VR_SUB_CONTROLLER_COMMON_H
#include "videoroll/youtube_source_provider_result.h"
#include <stdint.h>
#include <string.h>
#include <time.h>
/* Shared B166/B244 monotonic timing and exact provider phase/proof rules. */
static int64_t subscription_clock_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool subscription_delivery_shape(vr_youtube_subscription_phase phase,const vr_source_provider_delivery *input){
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
static uint64_t subscription_heartbeat_interval(int64_t ttl){
    uint64_t value=(uint64_t)ttl/3U;if(value<15U)value=15U;if(value>60U)value=60U;return value;
}
static bool subscription_heartbeat_schedule(uint64_t interval,int64_t *last,int64_t *next){
    int64_t now=subscription_clock_ms();if(now<0||now<*last||now>INT64_MAX-(int64_t)interval*1000)return false;
    *last=now;*next=now+(int64_t)interval*1000;return true;
}
typedef enum {SUB_EVENT_HELD,SUB_EVENT_NEEDS_FEED,SUB_EVENT_READY,SUB_EVENT_FAILED_READY} subscription_event_state;
static subscription_event_state subscription_event_classify(vr_youtube_subscription_phase phase,bool accepted,
    vr_source_provider_outcome provider,vr_youtube_subscription_phase current,const vr_error *e){
    if(!accepted){
        if(phase==VR_SUB_RSS&&provider==VR_SOURCE_PROVIDER_FAILED&&current==VR_SUB_FEED_FAILED&&
           e->code==VR_ERROR_UNAVAILABLE&&!strcmp(e->message,"all YouTube feed fetch attempts failed"))return SUB_EVENT_FAILED_READY;
        return SUB_EVENT_HELD;
    }
    if(current==VR_SUB_FEED_READY)return SUB_EVENT_READY;
    if((phase==VR_SUB_PRIMARY&&(current==VR_SUB_SHORTS||current==VR_SUB_RSS))||
       (phase==VR_SUB_SHORTS&&current==VR_SUB_RSS))return SUB_EVENT_NEEDS_FEED;
    return SUB_EVENT_HELD;
}
static vr_source_provider_outcome subscription_fixture_decode(const vr_source_provider_delivery *input,
    const atomic_bool *cancel,vr_source_provider_feed *feed,const char **detail){
    vr_source_provider_outcome outcome=vr_source_provider_decode(input,NULL,cancel,feed,detail);
    /* Original B166 synthetic scope. Real-looking IDs hold the entire feed. */
    if(outcome==VR_SOURCE_PROVIDER_OK){
        for(size_t i=0;i<feed->count;i++)if(memcmp(feed->items[i].id,"fixture",7U)){outcome=VR_SOURCE_PROVIDER_HELD;break;}
    }
    return outcome;
}
#endif
