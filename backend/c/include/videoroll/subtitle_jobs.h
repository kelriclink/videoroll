#ifndef VIDEOROLL_SUBTITLE_JOBS_H
#define VIDEOROLL_SUBTITLE_JOBS_H

#include "videoroll/db.h"
#include "videoroll/config.h"
#include <stdatomic.h>

int vr_subtitle_job_create(vr_db_pool *database, const char *root, const char *body,
                           size_t length, char **response, vr_error *error);
int vr_subtitle_retranslate_action(vr_db_pool *database, const char *root,
                                   const char *task_id, const char *body,
                                   size_t length, char **response, vr_error *error);
int vr_subtitle_manual_action(vr_db_pool *database, const char *root,
                              const char *task_id, const char *body,
                              size_t length, char **response, vr_error *error);
int vr_subtitle_resume_action(vr_db_pool *database, const char *root,
                              const char *task_id, char **response, vr_error *error);
/* Guarded historical subtitle resume used by the recent failed-task sweep. */
int vr_subtitle_resume_recent(vr_db_pool *database, const char *root,
                              const char *task_id, const char *updated_at,
                              const char *old_job_id,
                              const char *old_request_json,
                              const char *raw_key, char job_id[37],
                              vr_error *error);
int vr_subtitle_job_get(vr_db_pool *database, const char *job_id,
                        char **response, vr_error *error);

/* Automatic handoff admission only; does not run the selected stage. */
int vr_auto_subtitle_handoff(vr_db_pool *database,const char *task_id,
                             char **response,vr_error *error);

/* Native automatic publish admission only; no external submission. */
int vr_auto_publish_admission(vr_db_pool *database,const char *task_id,const char *dubbing_job_id,
                              bool native_bilibili,char **response,vr_error *error);

/* Automatic dubbing admission only (no runtime invocation). */
int vr_auto_dubbing_admission(vr_db_pool *database,const char *task_id,bool runtime_configured,
                              char **response,vr_error *error);

/* Native dubbing retry admission, including verified render reuse and P1 receipt. */
int vr_dubbing_retry_admission(vr_db_pool *database,const char *runtime,const char *root,const char *task_id,
                               const char *job_id,const atomic_bool *cancelled,char **response,vr_error *error);

/* Manual native prepublication admission only. */
int vr_manual_dubbing_admission(vr_db_pool *database,const vr_config *config,const char *task_id,
                                const char *body,size_t length,const atomic_bool *cancelled,
                                char **response,vr_error *error);

#endif
