#ifndef VIDEOROLL_PUBLISH_ALL_GUARD_H
#define VIDEOROLL_PUBLISH_ALL_GUARD_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Preflight / immutable receipt replay only. Never admits new publication. */
int vr_publish_all_guard(vr_db_pool *db,const vr_config *config,const char *task_id,
    const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
#endif
