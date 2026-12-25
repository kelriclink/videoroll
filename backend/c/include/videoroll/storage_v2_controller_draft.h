#ifndef VIDEOROLL_STORAGE_V2_CONTROLLER_DRAFT_H
#define VIDEOROLL_STORAGE_V2_CONTROLLER_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct vr_storage_v2_owner vr_storage_v2_owner;
typedef enum {VR_STORAGE_V2_HELD=0,VR_STORAGE_V2_STATS,VR_STORAGE_V2_HOLD_COMMITTED,
    VR_STORAGE_V2_WRITE_UNKNOWN,VR_STORAGE_V2_COMMITTED_READBACK_HELD} vr_storage_v2_outcome;
typedef struct {char key[1025];uint64_t seconds;} vr_storage_v2_hold_request;
int vr_storage_v2_hold_decode_draft(const char *,size_t,vr_storage_v2_hold_request *,vr_error *);
int vr_storage_v2_stats_draft(vr_db_pool *,const vr_storage_v2_owner *,const atomic_bool *,vr_storage_v2_outcome *,char **,vr_error *);
int vr_storage_v2_hold_draft(vr_db_pool *,const vr_storage_v2_owner *,const char *,size_t,const atomic_bool *,vr_storage_v2_outcome *,char **,vr_error *);
#endif
