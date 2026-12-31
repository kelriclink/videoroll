#ifndef VIDEOROLL_DOWNLOAD_RUNTIME_H
#define VIDEOROLL_DOWNLOAD_RUNTIME_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vr_download_progress_reporter vr_download_progress_reporter;

typedef struct {
    char job_id[37];
    char workflow_id[37];
    char task_id[37];
    char lease_token[37];
    int32_t attempts;
    int32_t max_attempts;
    int32_t generation;
} vr_download_job_lease;

typedef enum {
    VR_DOWNLOAD_FAILURE_NONE = 0,
    VR_DOWNLOAD_FAILURE_FORMAT_UNAVAILABLE,
    VR_DOWNLOAD_FAILURE_MEMBERS_ONLY,
    VR_DOWNLOAD_FAILURE_VERIFICATION,
    VR_DOWNLOAD_FAILURE_RATE_LIMITED,
    VR_DOWNLOAD_FAILURE_NETWORK,
    VR_DOWNLOAD_FAILURE_STALLED,
    VR_DOWNLOAD_FAILURE_DISK,
    VR_DOWNLOAD_FAILURE_OTHER
} vr_download_failure_kind;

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
/* Atomically claim one queued manual-download stage under the scheduler fence. */
bool vr_download_claim_manual(vr_db_pool *database, const char *task_id,
                              const char *workflow_id, unsigned int lease_seconds,
                              vr_download_job_lease *lease, bool *claimed,
                              vr_error *error);
/* Explicit manual-enqueued reuse only. Proof is asset id, key, SHA, size, URL;
 * the same latest asset and enqueue flags must still be present at claim. */
bool vr_download_claim_manual_enqueued(vr_db_pool *database, const char *task_id,
    const char *workflow_id, unsigned int lease_seconds, const char *const raw_proof[5],
    vr_download_job_lease *lease, bool *claimed, vr_error *error);
/* Dormant native owner gate. False until independently qualified. New claim
 * preserves caller outputs on the hard hold; raw_proof represents exact latest
 * ID/key/nullable SHA/nullable size/URL, or four NULLs and URL for absence. */
bool vr_download_manual_transfer_authorized(void);
bool vr_download_claim_manual_enqueued_transfer(vr_db_pool *database,const char *task_id,
    const char *workflow_id,unsigned int lease_seconds,const char *const raw_proof[5],
    vr_download_job_lease *lease,bool *claimed,vr_error *error);
/* Same scheduler admission fence, only for an explicit source-recovery generation. */
bool vr_download_claim_recovery(vr_db_pool *database, const char *task_id,
                                const char *workflow_id, unsigned int lease_seconds,
                                vr_download_job_lease *lease, bool *claimed,
                                vr_error *error);
/* Claim an explicitly selected ordinary queued download generation. This is
 * admission only: the caller must run and settle it through the Worker, not
 * the manual download endpoint. Excludes manual/recovery workflows. */
bool vr_download_claim_ordinary(vr_db_pool *database, const char *task_id,
                                const char *workflow_id, unsigned int lease_seconds,
                                vr_download_job_lease *lease, bool *claimed,
                                vr_error *error);
/* Atomically select and claim the next ordinary download across all tasks.
 * Admission-only primitive: caller must execute this exact returned lease,
 * never invoke an entrypoint that claims it again. Does not claim other
 * stages, manual/recovery workflows or an Index-Echo configuration. */
bool vr_download_claim_ordinary_next(vr_db_pool *database, unsigned int lease_seconds,
                                     vr_download_job_lease *lease, bool *claimed,
                                     vr_error *error);
/* Native Worker settlement, not the synchronous HTTP one-shot failure policy.
 * A failure uses the Rust retry budget/circuit breaker. The two known download
 * infrastructure reasons defer without a retry; NULL suspend refunds the attempt.
 * The caller must have observed a cooperative pause before selecting suspend. */
bool vr_download_worker_fail(vr_db_pool *database, const vr_download_job_lease *lease,
                             const char *message, vr_error *error);
bool vr_download_worker_defer(vr_db_pool *database, const vr_download_job_lease *lease,
                              const char *infrastructure, vr_error *error);
/* Typed syscall-origin failure only. Currently ENOSPC is the sole proven
 * I/O deferral; other errors are rejected before any settlement. The caller
 * must already have selected a local interruptible path, dropped all stage
 * guards, and handled pause and out-of-scope precedence. */
bool vr_download_worker_defer_io(vr_db_pool *database, const vr_download_job_lease *lease,
                                 const vr_error *io_failure, vr_error *error);
/* Migration-only bounded fallback for an unsupported ordinary path. Refund
 * the exact lease, delay 60s, preserve previous errors, no circuit breaker. */
bool vr_download_worker_scope_defer(vr_db_pool *database, const vr_download_job_lease *lease,
                                    const char *reason, vr_error *error);
/* Bound global reversible-stage maintenance to 100 candidates. DB-only;
 * does not claim jobs, quarantine publish, or start a Worker loop. */
bool vr_worker_reconcile_exhausted(vr_db_pool *database,unsigned long *changed,vr_error *error);
/* Only resident downloads. Synchronous downloads remain HTTP-owned. */
bool vr_worker_reconcile_exhausted_downloads(vr_db_pool *database, unsigned long *changed,
                                             vr_error *error);
/* Only current subtitle jobs with an absent or safely expired mirror. */
bool vr_worker_reconcile_exhausted_subtitles(vr_db_pool *database, unsigned long *changed,
                                             vr_error *error);
/* Only local/remote render stages, excluding remote Worker receipts. */
bool vr_worker_reconcile_exhausted_renders(vr_db_pool *database, unsigned long *changed,
                                          vr_error *error);
bool vr_worker_reboot_topology_local(bool remote_renderer_enabled,const char *worker_gateway);
bool vr_worker_recover_failed_subtitle(vr_db_pool *database,const char *storage_root,const char *job_id,vr_error *error);
bool vr_worker_recover_failed_dubbing(vr_db_pool *database,const char *storage_root,const char *job_id,vr_error *error);
bool vr_worker_recover_after_reboot(vr_db_pool *database,unsigned long *changed,vr_error *error);
bool vr_worker_reap_translation_traces(vr_db_pool *database,unsigned long *changed,vr_error *error);
bool vr_worker_requeue_expired_subtitles(vr_db_pool *database,unsigned long *changed,vr_error *error);
bool vr_worker_reclaim_paused_media(vr_db_pool *database,unsigned long *changed,vr_error *error);
/* No batch reconciliation: eligible batch-linked receipts roll back and count deferred. */
bool vr_worker_quarantine_publish_scoped(vr_db_pool *database,unsigned long *changed,
                                         unsigned long *deferred,vr_error *error);
/* Read the original durable global queue pause gate. */
bool vr_download_queue_paused(vr_db_pool *database, bool *paused, vr_error *error);
/* Renew only a live, current-generation YouTube download lease. */
bool vr_download_lease_heartbeat(vr_db_pool *database, const char *job_id,
                                 const char *lease_token,
                                 unsigned int lease_seconds, bool *held,
                                 vr_error *error);

#endif
