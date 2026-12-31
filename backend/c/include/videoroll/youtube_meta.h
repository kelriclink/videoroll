#ifndef VIDEOROLL_YOUTUBE_META_H
#define VIDEOROLL_YOUTUBE_META_H

#include "videoroll/artifact_commit.h"
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/download_runtime.h"

int vr_task_youtube_metadata(vr_db_pool *database, const char *storage_root,
                             const char *task_id, char **response,
                             vr_error *error);
int vr_task_youtube_metadata_fetch(vr_db_pool *database, const vr_config *config,
                                   const char *task_id, char **response,
                                   vr_error *error);
int vr_task_youtube_download_progress(vr_db_pool *database, const char *storage_root,
                                      const char *task_id, char **response,
                                      vr_error *error);

/* Prepare optional downloaded metadata without starting a media transfer.
 * The caller holds a native lease and commits the prepared receipt under the
 * same raw-asset/proof transaction. NULL info means optional metadata absent. */
typedef struct vr_youtube_downloaded_info vr_youtube_downloaded_info;
bool vr_youtube_downloaded_info_prepare(vr_db_pool *database,const vr_config *config,
                                        const char *media_key,const char *url,
                                        const vr_download_job_lease *lease,bool *suspended,
                                        vr_youtube_downloaded_info **info,vr_error *error);
bool vr_youtube_downloaded_info_persist(vr_db_transaction *tx,const char *storage_root,
                                        const char *task_id,const char *url,
                                        const vr_youtube_downloaded_info *info,vr_error *error);
void vr_youtube_downloaded_info_free(vr_youtube_downloaded_info *info);

typedef struct vr_youtube_downloaded_cover vr_youtube_downloaded_cover;
vr_youtube_downloaded_cover *vr_youtube_downloaded_cover_prepare(vr_db_pool *db,const vr_config *config,
        const char *task,const vr_youtube_downloaded_info *info,const vr_download_job_lease *lease,bool *suspended);
bool vr_youtube_downloaded_cover_persist(vr_db_transaction *tx,const char *root,const char *task,
        vr_youtube_downloaded_cover *cover,vr_error *error);
vr_artifact_commit_outcome vr_youtube_downloaded_cover_commit(
        vr_db_transaction **tx,vr_youtube_downloaded_cover *cover,vr_error *error);
void vr_youtube_downloaded_cover_free(vr_youtube_downloaded_cover *cover);

#endif
