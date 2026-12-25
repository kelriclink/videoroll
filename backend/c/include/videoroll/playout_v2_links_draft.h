#ifndef VIDEOROLL_PLAYOUT_V2_LINKS_DRAFT_H
#define VIDEOROLL_PLAYOUT_V2_LINKS_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_playout_links_owner vr_playout_links_owner;
typedef enum {VR_PLAYOUT_LINK_HELD=0,VR_PLAYOUT_LINK_READ,VR_PLAYOUT_LINK_DETACHED,
    VR_PLAYOUT_LINK_WRITE_UNKNOWN,VR_PLAYOUT_LINK_COMMITTED_READBACK_HELD} vr_playout_link_outcome;
/* Decoded optional query parameters only; raw ingress/auth not activated. */
int vr_playout_v2_list_draft(vr_db_pool *,const vr_playout_links_owner *,const char *task,const char *channel,
    const atomic_bool *,vr_playout_link_outcome *,char **,vr_error *);
int vr_playout_v2_get_draft(vr_db_pool *,const vr_playout_links_owner *,const char *id,
    const atomic_bool *,vr_playout_link_outcome *,char **,vr_error *);
int vr_playout_v2_detach_draft(vr_db_pool *,const vr_playout_links_owner *,const char *id,
    const atomic_bool *,vr_playout_link_outcome *,char **,vr_error *);
#endif
