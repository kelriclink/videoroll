#ifndef VR_MODEL_FINALIZE_VIRTUAL_H
#define VR_MODEL_FINALIZE_VIRTUAL_H
#include <stdbool.h>
/* Abstract tokens, not filesystem paths or operations. Whole virtual success
 * moves/removes a token; failure leaves tokens unchanged. */
typedef enum { VR_MODEL_DEST_EMPTY, VR_MODEL_DEST_OLD, VR_MODEL_DEST_NEW } vr_model_dest;
typedef struct {
    bool prior_exists, prior_stream_ok;
    bool backup_move_ok, stage_move_ok, restore_ok, backup_cleanup_ok;
    bool inspect_ok, stage_cleanup_ok;
} vr_model_finalize_virtual_input;
typedef enum {
    VR_MODEL_TRY_BACKUP_MOVE=1U, VR_MODEL_TRY_STAGE_MOVE=2U,
    VR_MODEL_TRY_RESTORE=4U, VR_MODEL_TRY_BACKUP_CLEANUP=8U,
    VR_MODEL_TRY_INSPECT=16U, VR_MODEL_TRY_STAGE_CLEANUP=32U
} vr_model_finalize_attempt;
typedef struct {
    vr_model_dest dest;
    bool old_backup, new_staging;
    unsigned attempts;
    /* Virtual completed state only; 0 is NOT an HTTP success. */
    bool ready;
    unsigned status;
    const char *detail;
} vr_model_finalize_virtual_result;
/* Pure snapshot finalization event simulation only. No actual files,
 * paths, rename, remove, size probe, model, provider, DB, or route. */
vr_model_finalize_virtual_result vr_model_finalize_virtual(const vr_model_finalize_virtual_input *);
#endif
