#ifndef VR_STANDALONE_PREFLIGHT_H
#define VR_STANDALONE_PREFLIGHT_H
#include <stdbool.h>
#include "videoroll/config.h"
#include "videoroll/db.h"

bool vr_ownership_bulk_preflight(vr_db_pool *db, const vr_config *cfg);

int vr_standalone_preflight(bool startup);

#endif
