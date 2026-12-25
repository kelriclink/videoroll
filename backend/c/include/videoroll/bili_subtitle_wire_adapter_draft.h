#ifndef VR_BILI_SUBTITLE_WIRE_ADAPTER_DRAFT_H
#define VR_BILI_SUBTITLE_WIRE_ADAPTER_DRAFT_H
#include "videoroll/bili_subtitle_continuation_draft.h"
#include "videoroll/config.h"
/* B162 operator binder: independent registry authority not minted, hard
 * default-off even if numeric macro enabled. No route/Worker caller. */
typedef struct vr_bili_subtitle_wire_adapter vr_bili_subtitle_wire_adapter;
typedef bool (*vr_bili_subtitle_exclusive_actor)(void *,const vr_bili_subtitle_claim_view *,
    const char *lease_token,const atomic_bool *,vr_error *);
bool vr_bili_subtitle_wire_adapter_new(vr_db_pool *,const vr_config *,const char *marker,const char *lease_token,
    unsigned selected_part,const char *selected_language,vr_bili_subtitle_exclusive_actor,void *,
    vr_bili_subtitle_wire_adapter **,vr_error *);
bool vr_bili_subtitle_wire_adapter_bind(vr_bili_subtitle_wire_adapter *,vr_bili_subtitle_track_operator *,vr_error *);
void vr_bili_subtitle_wire_adapter_free(vr_bili_subtitle_wire_adapter *);
#endif
