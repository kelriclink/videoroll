#ifndef VIDEOROLL_YOUTUBE_SOURCES_H
#define VIDEOROLL_YOUTUBE_SOURCES_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/download_runtime.h"

#include <stddef.h>

bool vr_youtube_sources_list_json(vr_db_pool *database, char **json,
                                  size_t *json_length, vr_error *error);
/* Canonical existing POST typed extraction; 0 accepted, else HTTP status. */
unsigned int vr_youtube_post_preflight(const char *handler,const char *path,
    const char *body,size_t body_length,bool json_mime,bool mime_present);

bool vr_youtube_sources_create_json(vr_db_pool *database, const vr_config *config,
                                    const char *body, size_t body_length,
                                    char **json, size_t *json_length,
                                    vr_error *error);
bool vr_youtube_sources_scan_json(vr_db_pool *database, const vr_config *config,
                                  const char *path, const char *body,
                                  size_t body_length, char **json,
                                  size_t *json_length, vr_error *error);
bool vr_youtube_sources_scan_identity_json(vr_db_pool *database,
                                           const vr_config *config,
                                           const char *body, size_t body_length,
                                           char **json, size_t *json_length,
                                           vr_error *error);
bool vr_youtube_sources_scan_start_json(vr_db_pool *database,
                                        const vr_config *config,
                                        const char *path, const char *body,
                                        size_t body_length, char **json,
                                        size_t *json_length, vr_error *error);
void vr_youtube_sources_wait_background(void);
bool vr_youtube_ingest_json(vr_db_pool *database, const char *body,
                            size_t body_length, bool *deduped,
                            char **json, size_t *json_length,
                            vr_error *error);
bool vr_youtube_sources_mutation_path_valid(const char *path);
bool vr_youtube_sources_patch_json(vr_db_pool *database, const char *path,
                                   const char *body, size_t body_length,
                                   char **json, size_t *json_length,
                                   unsigned int *rejection_status,bool *plain_error,
                                   vr_error *error);
bool vr_youtube_sources_delete_json(vr_db_pool *database, const char *path,
                                    char **json, size_t *json_length,
                                    vr_error *error);
bool vr_youtube_video_id_from_url(const char *raw, char output[12],
                                  vr_error *error);
bool vr_youtube_ingest_create_task(vr_db_pool *database, const char *video_id,
                                   const char *license, int priority,
                                   char task_uuid[37], bool *deduped,
                                   vr_error *error);
bool vr_youtube_extract_metadata_json(vr_db_pool *database,
                                      const vr_config *config,
                                      const char *url, char **json,
                                      size_t *json_length, vr_error *error);
bool vr_youtube_extract_metadata_json_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *url,
        char **json,size_t *json_length,vr_error *error);
bool vr_youtube_download_attempt(vr_db_pool *database, const vr_config *config,
                                 const vr_download_job_lease *lease,
                                 const char *url, const char *output_template,
                                 vr_download_failure_kind *failure,
                                 vr_error *error);
bool vr_youtube_download_run(vr_db_pool *database, const vr_config *config,
                             const vr_download_job_lease *lease,
                             const char *url, const char *directory_key,
                             char **storage_key, uint64_t *size_bytes,
                             int64_t *duration_ms, vr_error *error);

/* Root-level checkpoint probe (case-insensitive supported extensions, exact
 * source stem). No media transfer, NULL key if none. */
bool vr_youtube_download_find_root_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *directory_key,
        char **storage_key,uint64_t *size_bytes,int64_t *duration_ms,vr_error *error);

/* Probe an existing backend checkpoint without starting a transfer. A NULL
 * key on success means no complete backend media. */
bool vr_youtube_download_find_backend_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *directory_key,
        char **storage_key,uint64_t *size_bytes,int64_t *duration_ms,vr_error *error);

/* Same backend fallback runner, with the native Worker's cooperative pause
 * and fenced heartbeat before each attempt. A pause sets suspended=true. */
bool vr_youtube_download_run_worker(vr_db_pool *database, const vr_config *config,
                                    const vr_download_job_lease *lease,
                                    const char *url, const char *directory_key,
                                    char **storage_key, uint64_t *size_bytes,
                                    int64_t *duration_ms, bool *suspended,
                                    vr_error *error);

#endif
