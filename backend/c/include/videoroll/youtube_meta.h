#ifndef VIDEOROLL_YOUTUBE_META_H
#define VIDEOROLL_YOUTUBE_META_H

#include "videoroll/config.h"
#include "videoroll/db.h"

int vr_task_youtube_metadata(vr_db_pool *database, const char *storage_root,
                             const char *task_id, char **response,
                             vr_error *error);
int vr_task_youtube_metadata_fetch(vr_db_pool *database, const vr_config *config,
                                   const char *task_id, char **response,
                                   vr_error *error);
int vr_task_youtube_download_progress(vr_db_pool *database, const char *storage_root,
                                      const char *task_id, char **response,
                                      vr_error *error);

/* Validate a completed download's own info.json when present. Missing/truncated
 * metadata remains recoverable; never accept a valid document for another ID. */
bool vr_youtube_recovery_validate_sidecar(const char *storage_root, const char *media_key,
                                         const char *url, vr_error *error);

#endif
