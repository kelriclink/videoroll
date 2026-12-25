#ifndef VIDEOROLL_SYSTEM_OVERVIEW_DRAFT_H
#define VIDEOROLL_SYSTEM_OVERVIEW_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_system_overview_owner vr_system_overview_owner;
/* Independent from /system/resources. Dormant exact one-process DB and
 * host-observation owner, no public mint/route or real host process. Caller
 * output must be empty; returned body independent of cache lifetime. */
bool vr_system_overview_read(vr_system_overview_owner *owner,vr_db_pool *db,
    const atomic_bool *cancelled,char **body,size_t *length,vr_error *error);
#endif
