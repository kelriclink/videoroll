#ifndef VIDEOROLL_PUBLISH_PLATFORMS_H
#define VIDEOROLL_PUBLISH_PLATFORMS_H

#include "videoroll/config.h"
#include "videoroll/db.h"

bool vr_publish_platforms_json(vr_db_pool *database, const vr_config *config,
                               const char *platform, bool enabled,
                               char **json, vr_error *error);

#endif
