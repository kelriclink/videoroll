#ifndef VIDEOROLL_WORKDIR_MAINTENANCE_H
#define VIDEOROLL_WORKDIR_MAINTENANCE_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Read-only legacy workdir report; caller frees response. */
bool vr_workdir_maintenance_json(vr_db_pool *database, const atomic_bool *cancelled,
                                 char **response, vr_error *error);
#endif
