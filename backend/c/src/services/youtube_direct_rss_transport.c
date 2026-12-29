#define _POSIX_C_SOURCE 200809L
#include "youtube_rss_wire.h"

int64_t vr_youtube_direct_rss_clock(void){return now_ms();}

rss_wire_outcome vr_youtube_direct_rss_transport(const vr_youtube_subscription_intent *intent,
    const struct sockaddr_storage *answers,size_t count,int64_t deadline,const atomic_bool *stop,
    const char *ua,bool (*allow_socket)(void *),void *opaque,
    vr_source_provider_delivery *delivery,unsigned char **body){
    vr_egress_target target={0};struct sockaddr_storage pin={0};vr_egress_rejection reject={0};
    if(!allow_socket||!stop||!delivery||!body||*body||!rss_target(intent,&target)||
       !vr_egress_validate_answers(&target,answers,count,&pin,&reject))return RSS_HELD;
    return rss_exchange(&target,&pin,deadline,stop,ua,allow_socket,opaque,delivery,body);
}
