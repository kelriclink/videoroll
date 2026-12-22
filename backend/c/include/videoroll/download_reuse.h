#ifndef VIDEOROLL_DOWNLOAD_REUSE_H
#define VIDEOROLL_DOWNLOAD_REUSE_H

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stdint.h>

/* Probes an already opened regular video file and returns its duration in ms. */
bool vr_download_probe_duration(const char *binary, int file,
                                int64_t *milliseconds, vr_error *error);

/* Settle one explicitly selected manual download using its registered raw asset. */
bool vr_download_reuse(vr_db_pool *database, const vr_config *config,
                       const char *task_id, const char *workflow_id,
                       bool *settled, vr_error *error);

/* Verify/restore a completed recovery checkpoint under a native download lease. */
bool vr_download_recovery_checkpoint(vr_db_pool *database, const vr_config *config,
                                     const char *task_id, const char *workflow_id,
                                     bool *settled, vr_error *error);

#endif
