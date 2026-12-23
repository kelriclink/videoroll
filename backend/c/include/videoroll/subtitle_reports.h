#ifndef VIDEOROLL_SUBTITLE_REPORTS_H
#define VIDEOROLL_SUBTITLE_REPORTS_H
#include "videoroll/db.h"
#include <pthread.h>
#include <stdatomic.h>
/* Original/native quality report, off-reactor. Caller authorizes route. */
int vr_subtitle_quality_read(vr_db_pool *db, pthread_mutex_t *db_lane,
                             const char *storage_root, const char *task_id,
                             const atomic_bool *cancelled,
                             char **response, vr_error *error);
int vr_subtitle_translation_context_read(vr_db_pool *db,pthread_mutex_t *db_lane,
                                         const char *storage_root,const char *task_id,
                                         const atomic_bool *cancelled,
                                         char **response,vr_error *error);
/* Manual context update: original latest legacy job row lock and generated
 * artifact install. Caller authorizes body/path; runs off-reactor. */
int vr_subtitle_translation_context_write(vr_db_pool *db,pthread_mutex_t *db_lane,
                                          const char *storage_root,const char *task_id,
                                          const char *body,size_t body_length,
                                          const atomic_bool *cancelled,
                                          char **response,vr_error *error);
#endif
