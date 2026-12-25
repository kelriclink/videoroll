#ifndef VIDEOROLL_YOUTUBE_HOME_BROWSE_H
#define VIDEOROLL_YOUTUBE_HOME_BROWSE_H
#include "videoroll/youtube_home_scan.h"
/* Owned synthetic complete browse pages only. No source auth, session
 * cookies, network, URL, browser, provider, credential or actual response. */
typedef struct vr_youtube_home_browse vr_youtube_home_browse;
typedef enum {
    VR_HOME_BROWSE_HELD=0,VR_HOME_BROWSE_NEEDS_PAGE,VR_HOME_BROWSE_READY,VR_HOME_BROWSE_FAILED
} vr_youtube_home_browse_state;
typedef struct {bool independently_reviewed_synthetic_pages;} vr_youtube_home_browse_gate;
typedef struct {
    unsigned page; /* zero is FEwhat_to_watch, no token */
    const char *synthetic_continuation; /* borrowed until next event */
    size_t continuation_length;
} vr_youtube_home_browse_intent;
typedef struct {
    unsigned page;
    const char *synthetic_continuation;
    size_t continuation_length;
    bool complete_delivery;
    unsigned http_status;
    bool content_length_known;
    uint64_t content_length;
    const unsigned char *body;
    size_t body_length;
} vr_youtube_home_browse_page;
bool vr_youtube_home_browse_begin(vr_youtube_home_due *,const vr_youtube_home_browse_gate *,
    vr_youtube_home_browse **,vr_error *);
vr_youtube_home_browse_state vr_youtube_home_browse_get_state(const vr_youtube_home_browse *);
bool vr_youtube_home_browse_next(const vr_youtube_home_browse *,vr_youtube_home_browse_intent *);
vr_youtube_home_browse_state vr_youtube_home_browse_accept(vr_youtube_home_browse *,
    const vr_youtube_home_browse_page *,const atomic_bool *,vr_error *);
/* Once only. READY -> B123 consume and original response; FAILED -> B123
 * failure history (no response JSON). True means durable outcome applied,
 * not necessarily successful scan. HELD/uncertain never mutates claim. */
bool vr_youtube_home_browse_apply(vr_youtube_home_browse **,vr_youtube_home_due *,
    const atomic_bool *,vr_youtube_home_browse_state *,char **,size_t *,vr_error *);
void vr_youtube_home_browse_free(vr_youtube_home_browse *);
#endif
