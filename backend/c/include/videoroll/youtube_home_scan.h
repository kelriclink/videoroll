#ifndef VIDEOROLL_YOUTUBE_HOME_SCAN_H
#define VIDEOROLL_YOUTUBE_HOME_SCAN_H

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stddef.h>

bool vr_youtube_home_scan_run_json(vr_db_pool *database, const vr_config *config,
                                   char **json, size_t *json_length,
                                   vr_error *error);

#endif
