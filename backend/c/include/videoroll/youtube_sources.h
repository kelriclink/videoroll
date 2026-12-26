#ifndef VIDEOROLL_YOUTUBE_SOURCES_H
#define VIDEOROLL_YOUTUBE_SOURCES_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/download_runtime.h"

#include <stddef.h>
#include <stdatomic.h>

/* Native standalone Rust service detail; browser gateway intentionally denies. */
bool vr_youtube_sources_get_json(vr_db_pool *database,const char *path,const atomic_bool *cancel,
                                 char **json,size_t *length,vr_error *error);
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

/* Dormant scheduled subscription scan. Sole owner, private synthetic DB and
 * typed feed outcomes, no actual resolver/yt-dlp/RSS/credentials/worker. */
typedef struct vr_youtube_subscription_due vr_youtube_subscription_due;
typedef struct {bool owned_database_validated,isolated_synthetic_feed;} vr_youtube_subscription_gate;
typedef struct {char (*ids)[37];size_t count;} vr_youtube_subscription_ids;
typedef enum {VR_SUB_DUE_HELD=0,VR_SUB_DUE_SKIPPED,VR_SUB_DUE_READY,VR_SUB_DUE_ERROR} vr_youtube_subscription_result;
vr_youtube_subscription_result vr_youtube_subscription_due_list(vr_db_pool *,
    const vr_youtube_subscription_gate *,const atomic_bool *,vr_youtube_subscription_ids *,vr_error *);
void vr_youtube_subscription_ids_clear(vr_youtube_subscription_ids *);
/* Canonical ID from due list; rechecks pause and exact due predicate.
 * configured_ttl is already parsed original default900, minimum60. */
vr_youtube_subscription_result vr_youtube_subscription_due_claim(vr_db_pool *,
    const vr_youtube_subscription_gate *,const char *source_uuid,int64_t configured_ttl,
    const atomic_bool *,vr_youtube_subscription_due **,vr_error *);
typedef enum {VR_SUB_PRIMARY=0,VR_SUB_SHORTS,VR_SUB_RSS,VR_SUB_FEED_READY,VR_SUB_FEED_FAILED} vr_youtube_subscription_phase;
typedef struct {
    vr_youtube_subscription_phase phase;
    char canonical_type[9],canonical_id[129],derived_url[256];
    size_t scan_limit;bool auto_process;
} vr_youtube_subscription_intent;
bool vr_youtube_subscription_view(const vr_youtube_subscription_due *,vr_youtube_subscription_intent *);
bool vr_youtube_subscription_renew(vr_youtube_subscription_due *,const atomic_bool *,vr_error *);
typedef struct {char id[12];bool has_date;int64_t epoch;uint32_t nanoseconds;} vr_youtube_subscription_item;
/* Qualified synthetic normalized tab/RSS results only; no real parser or
 * network here. Empty successful flat feed triggers RSS when appropriate. */
bool vr_youtube_subscription_attempt(vr_youtube_subscription_due *,vr_youtube_subscription_phase,
    bool success,const vr_youtube_subscription_item *,size_t,const atomic_bool *,vr_error *);
/* Once only: returns original Rust scheduled ScanReport durable projection,
 * not the browser wrapper's DTO. Per-item source transaction remains private. */
bool vr_youtube_subscription_finish(vr_youtube_subscription_due *,const atomic_bool *,char **json,size_t *,vr_error *);
/* Distinguish exact committed report or known all-feed failure from
 * uncertain item effects (even if history settled). Existing bool
 * wrapper unchanged. A successful report may include an
 * enqueue error recorded in history, matching original Rust Ok(report).
 * Requires an empty output owner (*json == NULL), refuses existing report. */
typedef enum {VR_SUB_FINISH_HELD=0,VR_SUB_FINISH_SUCCEEDED,VR_SUB_FINISH_FAILED} vr_youtube_subscription_finish_outcome;
vr_youtube_subscription_finish_outcome vr_youtube_subscription_finish_owned(
    vr_youtube_subscription_due *,const atomic_bool *,char **json,size_t *,vr_error *);
/* In-memory free only; uncertain lease expires, never blind clearing. */
void vr_youtube_subscription_free(vr_youtube_subscription_due *);

#endif
