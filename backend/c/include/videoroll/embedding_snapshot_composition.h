#ifndef VIDEOROLL_EMBEDDING_SNAPSHOT_COMPOSITION_H
#define VIDEOROLL_EMBEDDING_SNAPSHOT_COMPOSITION_H
#include "videoroll/snapshot_request_tuple.h"
#include "videoroll/model_finalize_virtual.h"
#include <stdint.h>

/* Fixed fictional markers only; no actual configuration, paths, model,
 * filesystem, URLs, credentials, transport, promotion or cleanup. */
typedef enum {
    VR_ESC_DEFAULT_NAME,VR_ESC_EXPLICIT_NAME,VR_ESC_DISABLED,VR_ESC_BAD_NAME,
    VR_ESC_BAD_REVISION,VR_ESC_EMPTY_MODEL,VR_ESC_BAD_REPO,VR_ESC_WRAPPER_HELD
} vr_esc_request;
typedef enum {
    VR_ESC_EMPTY,VR_ESC_NESTED,VR_ESC_CAP,VR_ESC_MANIFEST_INVALID,
    VR_ESC_TOO_MANY,VR_ESC_BAD_PATH,VR_ESC_DECLARED_LIMIT,VR_ESC_ACTUAL_LIMIT,
    VR_ESC_OVERFLOW,VR_ESC_COLLISION
} vr_esc_manifest;

typedef struct {
    vr_esc_request request;
    vr_esc_manifest manifest;
    bool root_ok,probe_ok,prior_exists,force,prior_manifest_qualified,stage_ok;
    bool backup_ok,stage_move_ok,restore_ok,backup_cleanup_ok,inspect_ok,stage_cleanup_ok;
    uint64_t size_marker;
} vr_esc_input;

typedef struct {
    vr_snapshot_request_result tuple;
    unsigned phases; /* root1/probe2/manifest4/stage8/stream16/finalize32 */
    bool has_state;
    vr_model_finalize_virtual_result state;
    char *ledger; /* owned successful synthetic manifest ledger or NULL */
    unsigned status;
    const char *detail; /* public synthetic error, NULL on success */
    const char *path_marker;
    uint64_t size_marker;
} vr_esc_result;

/* True for complete qualified synthetic outcome only. No actual I/O.
 * The caller frees ledger when returned. */
bool vr_embedding_snapshot_composition(const vr_esc_input *,vr_esc_result *);
#endif
