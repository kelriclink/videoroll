#ifndef VR_H1_RECOMMEND_FIXED_CORE_H
#define VR_H1_RECOMMEND_FIXED_CORE_H
#include "videoroll/bilibili_recommend_trusted.h"
/* Noninstalled fixed-core variant, called only by the owned H1 role.
 * No generic legacy entry, runtime endpoint or caller supplied authority. */
int vr_h1_recommend_fixed_core(vr_db_pool *,const char *,size_t,
    const atomic_bool *,const atomic_bool *,int64_t,vr_model_usage_queue *,
    char **,bool *,vr_error *);
#endif
