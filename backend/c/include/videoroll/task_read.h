#ifndef VIDEOROLL_TASK_READ_H
#define VIDEOROLL_TASK_READ_H

#include "videoroll/db.h"

#include <stddef.h>

typedef enum {
    VR_TASK_READ_OK = 0,
    VR_TASK_READ_NOT_FOUND,
    VR_TASK_READ_ITEM_NOT_FOUND,
    VR_TASK_READ_ERROR
} vr_task_read_status;

typedef struct {
    char *data;
    size_t length;
} vr_json_payload;

bool vr_task_cursor_valid(const char *cursor);
bool vr_task_summary_tick(vr_db_pool *database, const char *storage_root, char after[37], vr_error *error);
bool vr_task_reconcile_tick(vr_db_pool *database, char after[37], vr_error *error);
vr_task_read_status vr_task_list_page_json(vr_db_pool *database, const char *status,
                                          long long limit, const char *cursor, const char *q,
                                          vr_json_payload *payload, vr_error *error);
bool vr_task_status_valid(const char *status);
vr_task_read_status vr_task_list_json(vr_db_pool *database, const char *storage_root,
                                      const char *status,
                                      long long limit, vr_json_payload *payload,
                                      vr_error *error);
vr_task_read_status vr_task_get_json(vr_db_pool *database, const char *storage_root,
                                     const char *task_id,
                                     vr_json_payload *payload, vr_error *error);
vr_task_read_status vr_task_pipeline_json(vr_db_pool *database, const char *task_id,
                                         long long limit, vr_json_payload *payload,
                                         vr_error *error);
/* Returns the compatibility POST-response view without read-time repair. */
vr_task_read_status vr_task_get_visible_json(vr_db_pool *database,
                                             const char *task_id,
                                             vr_json_payload *payload,
                                             vr_error *error);
vr_task_read_status vr_task_assets_json(vr_db_pool *database, const char *task_id,
                                        vr_json_payload *payload, vr_error *error);
/* Opens an asset only when its database row belongs to task_id. The caller
 * owns the returned descriptor and storage_key allocation. */
int vr_task_asset_open(vr_db_pool *database, const char *storage_root,
                       const char *task_id, const char *asset_id,
                       char **storage_key, uint64_t *file_size,
                       vr_error *error);
vr_task_read_status vr_task_subtitle_jobs_json(vr_db_pool *database,
                                               const char *task_id, long long limit,
                                               vr_json_payload *payload,
                                               vr_error *error);
vr_task_read_status vr_task_playout_assets_json(vr_db_pool *database,
                                                const char *task_id,
                                                vr_json_payload *payload,
                                                vr_error *error);
vr_task_read_status vr_task_converted_videos_json(vr_db_pool *database,
                                                  long long limit,
                                                  vr_json_payload *payload,
                                                  vr_error *error);
vr_task_read_status vr_task_dubbing_jobs_json(vr_db_pool *database,
                                              const char *task_id,
                                              long long limit,
                                              vr_json_payload *payload,
                                              vr_error *error);
vr_task_read_status vr_task_publish_jobs_json(vr_db_pool *database,
                                              const char *task_id,
                                              long long limit,
                                              vr_json_payload *payload,
                                              vr_error *error);
vr_task_read_status vr_task_publish_batches_json(vr_db_pool *database,
                                                 const char *task_id,
                                                 long long limit,
                                                 vr_json_payload *payload,
                                                 vr_error *error);
vr_task_read_status vr_task_publish_batch_json(vr_db_pool *database,
                                               const char *task_id,
                                               const char *batch_id,
                                               vr_json_payload *payload,
                                               vr_error *error);
vr_task_read_status vr_task_publish_meta_json(vr_db_pool *database,
                                              const char *storage_root,
                                              const char *task_id,
                                              vr_json_payload *payload,
                                              vr_error *error);
void vr_json_payload_clear(vr_json_payload *payload);

#endif
