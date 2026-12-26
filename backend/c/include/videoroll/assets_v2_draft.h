#ifndef VIDEOROLL_ASSETS_V2_DRAFT_H
#define VIDEOROLL_ASSETS_V2_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct vr_assets_v2_owner vr_assets_v2_owner;
typedef struct vr_assets_v2_download vr_assets_v2_download;
typedef struct {
    int status;uint64_t size,start,end,length;
    const char *mime,*cache_control,*accept_ranges,*nosniff;
} vr_assets_v2_range_plan;
/* Pure range/header plan. NULL range means missing/unrepresentable header
 * at a future qualified ingress; no actual stream. */
int vr_assets_v2_range_draft(const char *key,uint64_t size,const char *range,vr_assets_v2_range_plan *,vr_error *);
int vr_assets_v2_list_draft(vr_db_pool *,const vr_assets_v2_owner *,const char *,const atomic_bool *,char **,vr_error *);
int vr_assets_v2_download_prepare_draft(vr_db_pool *,const vr_assets_v2_owner *,const char *,const char *,
    const atomic_bool *,vr_assets_v2_download **,vr_assets_v2_range_plan *,vr_error *);
bool vr_assets_v2_download_close_draft(vr_assets_v2_download **,vr_error *);
#endif
