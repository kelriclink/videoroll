#ifndef VIDEOROLL_TASK_YOUTUBE_DOWNLOAD_H
#define VIDEOROLL_TASK_YOUTUBE_DOWNLOAD_H

#include "videoroll/config.h"
#include "videoroll/db.h"

/* Enqueue the original manual YouTube download workflow without executing it. */
int vr_task_youtube_download_enqueue_json(vr_db_pool *database,
                                          const char *storage_root,
                                          const char *task_id,
                                          char **json,
                                          vr_error *error);

/* Return the original download DTO when a valid raw asset already exists. */
int vr_task_youtube_download_json(vr_db_pool *database,
                                  const vr_config *config,
                                  const char *task_id,
                                  char **json,
                                  vr_error *error);

#endif
