#ifndef VIDEOROLL_NATIVE_SUBTITLE_LEASE_H
#define VIDEOROLL_NATIVE_SUBTITLE_LEASE_H
#include "videoroll/db.h"
#include "videoroll/config.h"
typedef struct {
    char job_id[37], workflow_id[37], task_id[37], lease_token[37];
    char operation_key[1021]; /* VARCHAR(255), UTF-8 up to four bytes per character */
    int32_t attempts, max_attempts, generation;
} vr_native_stage_lease;
typedef vr_native_stage_lease vr_native_subtitle_lease;
bool vr_native_render_fail(vr_db_pool *db,const vr_native_stage_lease *lease,
    const char *message,vr_error *error);
/* Explicit single-stage scope only. No dispatch, media or auto-start. */
bool vr_native_subtitle_claim(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_native_subtitle_lease *lease,bool *claimed,vr_error *error);
typedef bool (*vr_subtitle_admit)(vr_db_transaction *tx,void *context,bool *eligible,vr_error *error);
bool vr_native_subtitle_claim_external(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_subtitle_admit admit,void *context,vr_native_subtitle_lease *lease,
    bool *claimed,vr_error *error);
bool vr_subtitle_external_policy(vr_db_transaction *tx,const char *workflow,
    const vr_config *config,bool *parallel,vr_error *error);
bool vr_native_subtitle_render_policy(vr_db_transaction *tx,const char *workflow,vr_error *error);
/* Caller holds the Task, Workflow, Job and mirror locks and has validated all artifacts. */
bool vr_native_subtitle_finish_tx(vr_db_transaction *tx,const vr_native_subtitle_lease *lease,
    const char *receipt,bool silent,vr_error *error);
bool vr_native_subtitle_heartbeat(vr_db_pool *db,const char *job,const char *token,
    unsigned seconds,bool *held,vr_error *error);
/* Called only for ordinary classified failure; not suspend or infrastructure deferral. */
bool vr_native_subtitle_fail(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    const char *message,vr_error *error);
/* Provider/configuration failures consume the task budget, not the global circuit. */
bool vr_native_subtitle_scoped_fail(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    const char *message,vr_error *error);
/* Caller must classify the original typed error / cooperative pause first. */
typedef enum {
    VR_SUBTITLE_DEFER_GLOBAL_PAUSE=0,
    VR_SUBTITLE_DEFER_ASR_ADMISSION,
    VR_SUBTITLE_DEFER_GPU,
    VR_SUBTITLE_DEFER_CONNECTION,
    VR_SUBTITLE_DEFER_PROVIDER,
    VR_SUBTITLE_DEFER_DISK
} vr_native_subtitle_defer_reason;
bool vr_native_subtitle_defer(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    vr_native_subtitle_defer_reason reason,vr_error *error);
/* Best-effort telemetry cleanup after a local stage exits, even if its
 * native lease has expired. The caller must continue scheduler settlement
 * after a false result and must not refund or fail work because of it. */
bool vr_native_subtitle_interrupt_trace(vr_db_pool *db,const vr_native_subtitle_lease *lease,
    uint64_t *changed,vr_error *error);
/* Narrow completion of a verified historical legacy SRT; no ASR/render,
 * only already-started exact subtitle mirror and prior succeeded receipt. */
bool vr_native_subtitle_complete_reused_srt(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,const char *prior_job_id,const char *srt_key,vr_error *error);
/* Register already-written current-job canonical SRT bytes with exact
 * caller proof. No file write/rename, media, timing generation or settlement. */
bool vr_native_subtitle_register_srt(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,const char *sha256,uint64_t size_bytes,vr_error *error);
/* Synthetic-only existing startup mirror refresh; no profile resolution,
 * new mirror/log creation or ASR. Requires exact fixture config and proof. */
bool vr_native_subtitle_refresh_fixture_start(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,vr_error *error);
/* Synthetic-only new mirror with fixed original defaults + preexisting
 * immutable log. Explicit fixture endpoint/model + workflow marker. */
bool vr_native_subtitle_insert_fixture_start(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,vr_error *error);
/* Synthetic-only absent header creation + separate new mirror INSERT.
 * No mutable append, asset/registry registration, completion or dispatch. */
bool vr_native_subtitle_insert_fixture_fresh_log_start(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,vr_error *error);
/* Synthetic-only same-process fresh log ownership. Append is one fixed
 * original success line and mutable log ledger; never a path reopen or
 * stage completion. Finish always retains committed/attempted bytes. */
typedef struct vr_native_subtitle_fixture_owned_log vr_native_subtitle_fixture_owned_log;
bool vr_native_subtitle_fixture_owned_log_start(vr_db_pool *db,const char *root,
    const vr_native_subtitle_lease *lease,vr_native_subtitle_fixture_owned_log **out,vr_error *error);
bool vr_native_subtitle_fixture_owned_log_append(vr_db_pool *db,
    vr_native_subtitle_fixture_owned_log *owned,vr_error *error);
void vr_native_subtitle_fixture_owned_log_finish(vr_native_subtitle_fixture_owned_log *owned);
/* Existing registered current-job canonical snapshot recovery only.
 * Verifies bounded snapshot/SRT/optional ASS proof; no generation/registration. */
bool vr_native_subtitle_complete_snapshot(vr_db_pool *db,const char *storage_root,
    const vr_native_subtitle_lease *lease,vr_error *error);
/* Recover one registered snapshot. Claim, mirror and handoff commit together. */
bool vr_native_subtitle_snapshot_tick(vr_db_pool *db,const char *root,const char *task,
    const char *workflow,unsigned seconds,bool *settled,vr_error *error);
#endif
