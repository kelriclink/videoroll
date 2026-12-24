#include "videoroll/model_finalize_virtual.h"
#include <stddef.h>

vr_model_finalize_virtual_result vr_model_finalize_virtual(const vr_model_finalize_virtual_input *in){
    vr_model_finalize_virtual_result r={0};
    if(!in){r.detail="fixture hold";return r;}
    /* Capture prior exists, assume stable virtual tree and already created
     * fresh stage; no actual filesystem semantics. A failed operation leaves
     * whole abstract tokens unchanged. */
    r.dest=in->prior_exists?VR_MODEL_DEST_OLD:VR_MODEL_DEST_EMPTY;
    r.new_staging=true;
    r.status=500U;r.detail="internal server error";
    /* The earlier stream failure fixture is a qualified injected IO error. */
    if(!in->prior_stream_ok)goto error;
    if(in->prior_exists){
        r.attempts|=VR_MODEL_TRY_BACKUP_MOVE;
        if(!in->backup_move_ok)goto error;
        r.dest=VR_MODEL_DEST_EMPTY;r.old_backup=true;
    }
    r.attempts|=VR_MODEL_TRY_STAGE_MOVE;
    if(!in->stage_move_ok){
        if(in->prior_exists){
            r.attempts|=VR_MODEL_TRY_RESTORE;
            if(in->restore_ok){r.dest=VR_MODEL_DEST_OLD;r.old_backup=false;}
        }
        goto error;
    }
    r.dest=VR_MODEL_DEST_NEW;r.new_staging=false;
    if(in->prior_exists){
        r.attempts|=VR_MODEL_TRY_BACKUP_CLEANUP;
        if(in->backup_cleanup_ok)r.old_backup=false;
    }
    r.attempts|=VR_MODEL_TRY_INSPECT;
    if(!in->inspect_ok){r.status=502U;r.detail="upstream temporarily unavailable";goto error;}
    r.ready=true;r.status=0U;r.detail=NULL;return r;
error:
    /* Original always attempts stage cleanup on error; after successful
     * promotion the virtual staging token is absent. A virtual cleanup
     * failure is ignored and never changes the original result error. */
    r.attempts|=VR_MODEL_TRY_STAGE_CLEANUP;
    if(in->stage_cleanup_ok)r.new_staging=false;
    return r;
}
