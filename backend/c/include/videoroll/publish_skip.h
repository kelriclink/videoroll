#ifndef VR_PUBLISH_SKIP_H
#define VR_PUBLISH_SKIP_H
#include "videoroll/db.h"

/* One ordinary Publish or Cleanup transition, no remote work or asset changes. */
bool vr_publish_skip_tick(vr_db_pool *db, bool *worked, vr_error *error);
#endif
