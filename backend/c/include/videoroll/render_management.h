#ifndef VIDEOROLL_RENDER_MANAGEMENT_H
#define VIDEOROLL_RENDER_MANAGEMENT_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

bool vr_render_management_workers_json(vr_db_pool *database, bool native,
                                       char **json, size_t *json_length,
                                       vr_error *error);
bool vr_render_management_worker_update_json(
    vr_db_pool *database, const char *worker_id, bool native,
    bool writes_enabled, const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error);
bool vr_render_management_worker_revoke_json(
    vr_db_pool *database, const char *worker_id, bool native,
    bool writes_enabled, char **json, size_t *json_length, vr_error *error);
bool vr_render_management_device_update_json(
    vr_db_pool *database, const char *worker_id,
    const char *device_id, size_t device_id_length, bool native,
    bool writes_enabled, const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error);
bool vr_render_management_enrollments_json(vr_db_pool *database, bool native,
                                           char **json, size_t *json_length,
                                           vr_error *error);
bool vr_render_management_enrollment_create_json(
    vr_db_pool *database, const char *request_body, size_t request_body_length,
    bool native, bool writes_enabled, const char *request_origin,
    char **json, size_t *json_length, vr_error *error);
bool vr_render_management_enrollment_revoke_json(
    vr_db_pool *database, const char *enrollment_id, bool native,
    bool writes_enabled, char **json, size_t *json_length, vr_error *error);
bool vr_render_management_executions_json(vr_db_pool *database,
                                          const char *worker_id,
                                          const char *task_id,
                                          const char *state,
                                          int64_t limit, bool native,
                                          bool historical_p2,
                                          char **json, size_t *json_length,
                                          vr_error *error);
bool vr_render_management_execution_json(vr_db_pool *database,
                                         const char *execution_id,
                                         bool native, bool historical_p2,
                                         char **json, size_t *json_length,
                                         vr_error *error);
bool vr_render_management_execution_action_json(
    vr_db_pool *database, const char *execution_id, bool requeue,
    bool native, bool historical_p2, bool writes_enabled,
    const char *request_body, size_t request_body_length,
    char **json, size_t *json_length, vr_error *error);

int vr_worker_claim(vr_db_pool *db, const char *storage_root,
                    const char *worker_id, const char *authorization,
                    const char *body, size_t body_length, char **response);
int vr_worker_artifact_open(vr_db_pool *db, const char *storage_root,
                            const char *authorization, const char *execution_id,
                            const char *role, size_t role_length,
                            int *descriptor, uint64_t *file_size,
                            const char **detail);
int vr_worker_output_probe(vr_db_pool *db, const char *authorization,
                           const char *execution_id, const char *fence_token,
                           char **response, size_t *response_length,
                           char *detail, size_t detail_capacity);

typedef struct vr_worker_output_upload vr_worker_output_upload;
int vr_worker_output_upload_begin(vr_db_pool *db, const char *storage_root,
                                  const char *ffprobe_binary,
                                  const char *authorization,
                                  const char *execution_id,
                                  const char *content_type,
                                  vr_worker_output_upload **upload,
                                  const char **detail);
int vr_worker_output_upload_feed(vr_worker_output_upload *upload,
                                 const void *data, size_t length,
                                 const char **detail);
int vr_worker_output_upload_finish(vr_worker_output_upload *upload,
                                   char **response, size_t *response_length,
                                   const char **detail);
void vr_worker_output_upload_abort(vr_worker_output_upload *upload);

int vr_worker_wire(vr_db_pool *db,const char *action,const char *id,const char *auth,
                   const char *storage_root,
                   const char *body,size_t length,bool allow_legacy,char **response);
int vr_worker_execution_fail(vr_db_pool *db, const char *execution_id,
                             const char *credential_hash, const char *body,
                             size_t body_length, char **response);
int vr_worker_execution_complete(vr_db_pool *db, const char *storage_root,
                                 const char *execution_id,
                                 const char *credential_hash, const char *body,
                                 size_t body_length, char **response);

#endif
