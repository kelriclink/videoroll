#ifndef VIDEOROLL_SYSTEM_RESOURCE_RUNTIME_H
#define VIDEOROLL_SYSTEM_RESOURCE_RUNTIME_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* One owning sampler per orchestrator context. No sampling until request.
 * Read off event loop; destroy after HTTP jobs drain. */
typedef struct vr_resource_runtime vr_resource_runtime;
vr_resource_runtime *vr_resource_runtime_create(const char *storage_root);
void vr_resource_runtime_destroy(vr_resource_runtime *);
int vr_resource_runtime_read(vr_resource_runtime *,vr_db_pool *,const atomic_bool *,char **body);
#endif
