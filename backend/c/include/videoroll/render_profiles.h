#ifndef VIDEOROLL_RENDER_PROFILES_H
#define VIDEOROLL_RENDER_PROFILES_H
#include "videoroll/db.h"
#include <stdatomic.h>
int vr_render_profiles(vr_db_pool *,bool,const char *,size_t,const atomic_bool *,
                       char **,char detail[512],bool *,vr_error *);
#endif
