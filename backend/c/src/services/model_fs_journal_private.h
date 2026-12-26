#ifndef VR_MODEL_FS_JOURNAL_PRIVATE_H
#define VR_MODEL_FS_JOURNAL_PRIVATE_H
#include "videoroll/model_fs_owner.h"
/* Private phase notifications only inside the already gated model-delete
 * operator. No constructor, lock acquisition, orphan adoption or replay.
 * Both descriptors refer to the exact pinned original/quarantine inode. */
typedef enum {
    VR_MODEL_DEL_INTENT=1,VR_MODEL_DEL_QUARANTINE,VR_MODEL_DEL_MOVE_INTENT,
    VR_MODEL_DEL_MOVED,VR_MODEL_DEL_ERASE_INTENT,VR_MODEL_DEL_REMOVED,
    VR_MODEL_DEL_RESTORE_INTENT,VR_MODEL_DEL_RESTORED
} vr_model_delete_journal_phase;
vr_model_fs_result vr_model_fs_delete_journal(vr_model_fs_owner *,
    vr_model_delete_journal_phase,const char *quarantine,int original_fd,int quarantine_fd,
    const unsigned char fingerprint[32]);
#endif
