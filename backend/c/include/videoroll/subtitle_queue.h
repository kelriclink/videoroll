#ifndef VIDEOROLL_SUBTITLE_QUEUE_H
#define VIDEOROLL_SUBTITLE_QUEUE_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Read-only native broker snapshot. No job claims or concurrency changes. */
bool vr_subtitle_broker_snapshot(vr_db_pool *db,char **response,vr_error *error);
bool vr_subtitle_queue_settings_snapshot(vr_db_pool *db,uint32_t worker_count,
                                          char **response,vr_error *error);
int vr_subtitle_queue_settings_write(vr_db_pool *db,uint32_t worker_count,
                                     const char *body,size_t length,char **response,
                                     const char **detail,vr_error *error);
bool vr_subtitle_task_queue_read(vr_db_pool *db,uint32_t worker_count,int64_t limit,
                                  const char *storage_root,const atomic_bool *cancel,char **response,vr_error *error);
/* Read status-only broker frame + live assignment projection. Never starts
 * inference; local CUDA resident sessions are not implemented in C. */
bool vr_subtitle_asr_runtime_read(vr_db_pool *db,const char *storage_root,
                                   const atomic_bool *cancel,char **response,vr_error *error);
int vr_queue_pause_put(vr_db_pool *,const char *,size_t,const atomic_bool *,char **,const char **,bool *,vr_error *);
bool vr_terminal_cleanup_progress(vr_db_pool *,char **,vr_error *);
#endif
