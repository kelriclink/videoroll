#ifndef VR_V2_RAW_ASSET_UPLOAD_DRAFT_H
#define VR_V2_RAW_ASSET_UPLOAD_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_raw_upload_owner vr_v2_raw_upload_owner;
typedef struct vr_v2_raw_upload vr_v2_raw_upload;
typedef struct vr_v2_raw_chunk_receipt vr_v2_raw_chunk_receipt;
typedef enum {VR_RAW_UPLOAD_HELD=0,VR_RAW_UPLOAD_STREAMING,VR_RAW_UPLOAD_EOF,
    VR_RAW_UPLOAD_REJECTED,VR_RAW_UPLOAD_WRITE_UNKNOWN,VR_RAW_UPLOAD_ACK_HELD,VR_RAW_UPLOAD_CREATED} vr_raw_upload_state;
typedef struct {vr_raw_upload_state state;unsigned status;char *body;size_t length;} vr_raw_upload_result;
/* Each phase requires a fresh empty result; internal streaming handoff,
 * never HTTP 200 at begin. No trusted owner or
 * raw-body receipt mint exists; actual route and stream are not enabled. */
bool vr_v2_raw_upload_begin(vr_db_pool *,vr_v2_raw_upload_owner *,const atomic_bool *,
    vr_v2_raw_upload **,vr_raw_upload_result *,vr_error *);
bool vr_v2_raw_upload_accept(vr_v2_raw_upload *,const vr_v2_raw_chunk_receipt *,const atomic_bool *,vr_raw_upload_result *,vr_error *);
bool vr_v2_raw_upload_finish(vr_v2_raw_upload *,const atomic_bool *,vr_raw_upload_result *,vr_error *);
#endif
