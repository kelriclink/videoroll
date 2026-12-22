#ifndef VIDEOROLL_DOWNLOAD_REUSE_H
#define VIDEOROLL_DOWNLOAD_REUSE_H

#include "videoroll/config.h"
#include "videoroll/db.h"

/* Settle one explicitly selected manual download using its registered raw asset. */
bool vr_download_reuse(vr_db_pool *database, const vr_config *config,
                       const char *task_id, const char *workflow_id,
                       bool *settled, vr_error *error);

#endif
