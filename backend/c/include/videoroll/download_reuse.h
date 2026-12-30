#ifndef VIDEOROLL_DOWNLOAD_REUSE_H
#define VIDEOROLL_DOWNLOAD_REUSE_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/download_runtime.h"
#include "videoroll/storage.h"

#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>

/* Probes an already opened regular video file and returns its duration in ms. */
bool vr_download_probe_duration(const char *binary, int file,
                                int64_t *milliseconds, vr_error *error);
/* First video stream, using the same pinned file and bounded probe. */
bool vr_probe_video_dimensions(const char *binary,int file,uint32_t dimensions[2],vr_error *error);
bool vr_probe_video_dimensions_controlled(const char *binary,int file,uint32_t dimensions[2],
    vr_storage_digest_guard callback,void *context,vr_error *error);

typedef struct {
    uint32_t width,height;
    double duration_seconds, frame_rate;
    uint64_t video_bitrate;
    char frame_rate_rational[24];
    unsigned bit_depth;
    bool soft_sub, has_audio;
} vr_video_probe;

/* A Matroska container with a SubRip stream is a soft-subtitle output. */
bool vr_probe_video_controlled(const char *binary,int file,vr_video_probe *probe,
    vr_storage_digest_guard callback,void *context,vr_error *error);
bool vr_probe_subtitle_media(const char *binary,int file,vr_video_probe *probe,
    vr_storage_digest_guard callback,void *context,vr_error *error);

bool vr_download_probe_duration_cancelable(const char *binary,int file,
    const atomic_bool *cancel,int64_t *milliseconds,vr_error *error);

/* Same probe under the scoped Worker lease; guard errors are not media failures. */
bool vr_download_probe_duration_worker(vr_db_pool *database, const vr_config *config,
    const vr_download_job_lease *lease, bool *suspended, int file,
    int64_t *milliseconds, vr_error *error);

/* Settle one explicitly selected manual download using its registered raw asset. */
bool vr_download_reuse(vr_db_pool *database, const vr_config *config,
                       const char *task_id, const char *workflow_id,
                       bool *settled, vr_error *error);

/* Run one scoped enqueued manual Download reuse only. Never transfer a file. */
bool vr_download_manual_enqueued_reuse(vr_db_pool *database, const vr_config *config,
                                      const char *task_id, const char *workflow_id,
                                      bool *settled, vr_error *error);

/* Dormant explicit manual-enqueued Worker transfer. Requires an empty
 * settlement output, and a separately qualified native owner (hard false).
 * Existing reuse-only wrapper and synchronous HTTP routes are unchanged. */
bool vr_download_manual_enqueued_transfer_run(vr_db_pool *database,const vr_config *config,
    const char *task_id,const char *workflow_id,bool *settled,vr_error *error);

/* One local resident iteration. The claim determines which settlement to use. */
bool vr_download_resident_tick(vr_db_pool *database, const vr_config *config,
                               bool *processed, bool *settled, vr_error *error);

/* Run one ordinary Worker attempt for a registered task-owned raw asset.
 * Only supported task-owned namespaces and non-Echo workflows; never starts
 * external download or subtitle work. */
bool vr_download_ordinary_reuse(vr_db_pool *database, const vr_config *config,
                                const char *task_id, const char *workflow_id,
                                bool *settled, vr_error *error);

/* Ordinary non-Echo Worker acquisition/reuse, including safe restoration
 * of a missing historical raw with the exact registered checksum and size. */
bool vr_download_ordinary_run(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error);

/* One ordinary queue iteration. Select and execute exactly one lease; no
 * worker loop, remote dispatch, publication or further stage execution. */
bool vr_download_ordinary_tick(vr_db_pool *database, const vr_config *config,
                               bool *processed, bool *settled, vr_error *error);

/* Resident only: local registered raw, no acquisition or stage dispatch.
 * Any false return is fatal; never retry an unconfirmed transaction. */
bool vr_download_local_tick(vr_db_pool *database, const vr_config *config,
                            const volatile sig_atomic_t *stop, bool *processed, vr_error *error);

/* Verify/restore a completed recovery checkpoint under a native download lease. */
bool vr_download_recovery_checkpoint(vr_db_pool *database, const vr_config *config,
                                     const char *task_id, const char *workflow_id,
                                     bool *settled, vr_error *error);

/* One explicitly scoped Worker attempt for a completed recovery checkpoint.
 * A handled failure may return true with settled=false (no success receipt). */
bool vr_download_recovery_tick(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error);

/* Execute one scoped recovery attempt, including an absent-media yt-dlp
 * transfer with the same native lease and no-overwrite historical proof. */
bool vr_download_recovery_run(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error);

#endif
