#ifndef VIDEOROLL_SYSTEM_OVERVIEW_DRAFT_H
#define VIDEOROLL_SYSTEM_OVERVIEW_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_system_overview_owner vr_system_overview_owner;
/* Per-listener cache. Destroy only after all HTTP workers have drained. */
vr_system_overview_owner *vr_overview_create(vr_db_pool *,uint32_t workers);
void vr_overview_destroy(vr_system_overview_owner *);
bool vr_system_overview_read(vr_system_overview_owner *owner,vr_db_pool *db,
    const atomic_bool *cancelled,char **body,size_t *length,vr_error *error);
#endif
