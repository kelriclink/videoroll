#ifndef VR_DUBBING_SKIP_H
#define VR_DUBBING_SKIP_H

#include "videoroll/db.h"

/* NULL/NULL scans the ordinary lane; otherwise both IDs must be supplied.
 * Completes at most one skipped dubbing operation; never publishes. */
bool vr_dubbing_skip_tick(vr_db_pool *db,const char *task,const char *workflow,
                          bool *worked,vr_error *error);

#endif
