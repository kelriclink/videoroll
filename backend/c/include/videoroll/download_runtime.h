#ifndef VIDEOROLL_DOWNLOAD_RUNTIME_H
#define VIDEOROLL_DOWNLOAD_RUNTIME_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vr_download_progress_reporter vr_download_progress_reporter;

typedef struct {
    int64_t downloaded_bytes;
    bool has_total_bytes;
    int64_t total_bytes;
    bool has_speed_bytes_per_second;
    double speed_bytes_per_second;
    bool has_eta_seconds;
    int32_t eta_seconds;
    int16_t percent;
} vr_download_progress;

bool vr_download_progress_reporter_create(vr_download_progress_reporter **reporter,
                                          vr_error *error);
void vr_download_progress_reporter_free(vr_download_progress_reporter *reporter);
/* Unknown/malformed protocol lines are ignored. A complete line is limited to 8 KiB. */
bool vr_download_progress_reporter_feed(vr_download_progress_reporter *reporter,
                                        const char *line, size_t line_length,
                                        vr_download_progress *progress,
                                        bool *has_progress, bool *finished,
                                        vr_error *error);
/* Mirrors Rust download_runtime::record: stale leases update no task progress. */
bool vr_download_progress_record(vr_db_pool *database, const char *job_id,
                                 const char *lease_token,
                                 const vr_download_progress *progress,
                                 bool *recorded, vr_error *error);

#endif
