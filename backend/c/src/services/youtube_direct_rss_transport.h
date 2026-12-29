#ifndef VR_PRIVATE_YOUTUBE_DIRECT_RSS_TRANSPORT_H
#define VR_PRIVATE_YOUTUBE_DIRECT_RSS_TRANSPORT_H

#include "videoroll/youtube_source_provider_result.h"
#include <sys/socket.h>

/* Shared with B153; the worker supplies the live claim probe, not a URL or
 * resolver callback. Link wrappers in the test executable are not shipped. */
typedef enum {RSS_HELD=0,RSS_TRANSFER_FAILED,RSS_DELIVERY_READY} rss_wire_outcome;
int64_t vr_youtube_direct_rss_clock(void);
rss_wire_outcome vr_youtube_direct_rss_transport(const vr_youtube_subscription_intent *,
    const struct sockaddr_storage *,size_t,int64_t,const atomic_bool *,const char *,
    bool (*allow_socket)(void *),void *,vr_source_provider_delivery *,unsigned char **);
#endif
