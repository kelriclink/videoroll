#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_DOWNLOAD_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_DOWNLOAD_H
#include "videoroll/embedding_manifest_fixture.h"
#include "videoroll/snapshot_request_tuple.h"
#include "videoroll/model_finalize_virtual.h"

/* Offline source adapter only. No DB, filesystem, model, credentials,
 * worker, provider or HTTP route. Synthetic caller owns a single plan. */
typedef struct vr_embedding_download_plan vr_embedding_download_plan;
typedef struct {
    bool raw_target_validated, auth_validated, isolated_synthetic_events;
} vr_embedding_download_gate;
typedef struct {
    bool config_ok, writes_enabled;
    vr_snapshot_text effective_root; /* already qualified effective config text */
} vr_embedding_download_config;
typedef struct {unsigned status;char detail[192];} vr_embedding_download_error;
/* Split typed extraction before loading config, then materialize. No
 * DB/FS, config reads, settings writes or authority; opaque parsed fields
 * retain exact lengths and null/missing semantics. */
typedef struct vr_embedding_download_request vr_embedding_download_request;
bool vr_embedding_download_parse_request(const char *,size_t,const atomic_bool *,
    vr_embedding_download_request **,vr_embedding_download_error *);
void vr_embedding_download_request_free(vr_embedding_download_request *);
bool vr_embedding_download_materialize_request(const vr_embedding_download_request *,
    const vr_embedding_download_config *,const atomic_bool *,vr_snapshot_request_result *,
    char **root,vr_embedding_download_error *);
/* Shared pure typed extraction + effective-root selection. No route,
 * authority or configuration access. The caller owns root when returned;
 * NULL selected root is the existing NUL path hold, not authorization.
 * Preserve original extraction/config/gate order; never HTTP success. */
bool vr_embedding_download_materialize(const vr_embedding_download_config *,
    const char *,size_t,const atomic_bool *,vr_snapshot_request_result *tuple,char **root,
    vr_embedding_download_error *);
/* Returns true for a typed internal plan, NEVER an HTTP success. */
bool vr_embedding_download_begin(const vr_embedding_download_gate *,const vr_embedding_download_config *,
    const char *,size_t,const atomic_bool *,vr_embedding_download_plan **,vr_embedding_download_error *);
typedef struct {
    const vr_snapshot_request_result *tuple; /* repo/name/revision text, not URLs */
    const char *root; /* selected synthetic text only; not path authorization */
} vr_embedding_download_view;
bool vr_embedding_download_view_plan(const vr_embedding_download_plan *,vr_embedding_download_view *);
/* Inject root creation/probe and force handling in original order. */
bool vr_embedding_download_destination(vr_embedding_download_plan *,bool root_ok,bool probe_ok,bool prior_exists,
    vr_embedding_download_error *);
/* Inject already-qualified settings/proxy/manifest HTTP outcome, typed manifest,
 * then synthetic stage creation. No credential material accepted. */
bool vr_embedding_download_manifest(vr_embedding_download_plan *,bool upstream_ok,const char *,size_t,
    bool stage_ok,const atomic_bool *,vr_embedding_download_error *);
bool vr_embedding_download_done(const vr_embedding_download_plan *);
bool vr_embedding_download_next(vr_embedding_download_plan *,vr_embedding_manifest_file *,vr_embedding_download_error *);
bool vr_embedding_download_response(vr_embedding_download_plan *,size_t,bool upstream_ok,bool create_ok,vr_embedding_download_error *);
bool vr_embedding_download_chunk(vr_embedding_download_plan *,size_t,uint64_t,vr_embedding_download_error *);
bool vr_embedding_download_stream_failure(vr_embedding_download_plan *,size_t,bool upstream_error,vr_embedding_download_error *);
bool vr_embedding_download_sync(vr_embedding_download_plan *,size_t,bool,vr_embedding_download_error *);
/* Only injected virtual whole-token operations; no rename/remove/inspection.
 * prior_exists/prior_stream_ok in flags ignored, derived from plan. Returns
 * synthetic ledger and streamed bytes (not on-disk dir_bytes) only on a
 * successful virtual finalization projection. No HTTP success receipt. */
bool vr_embedding_download_finalize(vr_embedding_download_plan *,const vr_model_finalize_virtual_input *,
    vr_model_finalize_virtual_result *,uint64_t *size,char **ledger,vr_embedding_download_error *);
void vr_embedding_download_cancel(vr_embedding_download_plan *);
void vr_embedding_download_free(vr_embedding_download_plan *);
#endif
