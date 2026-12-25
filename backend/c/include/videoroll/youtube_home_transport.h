#ifndef VIDEOROLL_YOUTUBE_HOME_TRANSPORT_H
#define VIDEOROLL_YOUTUBE_HOME_TRANSPORT_H
#include "videoroll/youtube_home_browse.h"
/* Dormant direct fixed-host Home wire source. No caller-supplied cookie,
 * key, URL, header, proxy, resolver callbacks or credential authority.
 * Private owned synthetic marker session is unimplemented and hard false.
 * True means B158/B123 durable outcome applied, explicit READY or FAILED. */
bool vr_youtube_home_transport_execute_draft(vr_youtube_home_due *,const atomic_bool *,
    vr_youtube_home_browse_state *,char **,size_t *,vr_error *);
#endif
