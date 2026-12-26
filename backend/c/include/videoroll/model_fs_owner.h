#ifndef VIDEOROLL_MODEL_FS_OWNER_H
#define VIDEOROLL_MODEL_FS_OWNER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
/* Dormant local Linux owner. No root or lock provisioning, no request
 * paths here. Anchor/root fd and expected identity are independently
 * configured operator evidence, not client authority. */
typedef struct vr_model_fs_owner vr_model_fs_owner;
typedef enum {
    VR_MODEL_FS_OK,VR_MODEL_FS_HELD,VR_MODEL_FS_NO_EFFECT,
    VR_MODEL_FS_BUSY,VR_MODEL_FS_UNCERTAIN
} vr_model_fs_result;
typedef struct {
    int anchor_fd,root_fd;
    const char *root_leaf;
    uint64_t anchor_dev,anchor_ino,root_dev,root_ino,root_mount;
    uint64_t lock_dev,lock_ino;
    bool exclusive_all_writers_and_active_model_users;
} vr_model_fs_root_proof;
/* Gate and real operator proof required; duplicates supplied fds, opens
 * existing exact .vr-model-writer.lock, LOCK_EX|LOCK_NB. Retains owner
 * if verification uncertain after acquisition; never create lock/root. */
vr_model_fs_result vr_model_fs_acquire(const vr_model_fs_root_proof *,const char *model_name,
    bool operator_qualified,int64_t deadline_ms,const atomic_bool *,vr_model_fs_owner **);
/* Nonmutating owner proof and retained poison (B155 common seam). */
vr_model_fs_result vr_model_fs_verify(vr_model_fs_owner *);
void vr_model_fs_retain_uncertain(vr_model_fs_owner *);
/* B159 upload spool under the exact locked Whisper root; separately
 * private authority absent. Never creates root or accepts a client path. */
typedef struct {
    int fd;
    uint64_t dev,ino,mount,size;
    int64_t mtime_sec,mtime_ns,ctime_sec,ctime_ns;
} vr_model_fs_spool_info;
vr_model_fs_result vr_model_fs_spool_create(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_spool_write(vr_model_fs_owner *,const unsigned char *,size_t);
vr_model_fs_result vr_model_fs_spool_seal(vr_model_fs_owner *,uint64_t expected);
vr_model_fs_result vr_model_fs_spool_info_get(vr_model_fs_owner *,vr_model_fs_spool_info *);
bool vr_model_fs_spool_verify(vr_model_fs_owner *,int readonly_fd);
vr_model_fs_result vr_model_fs_spool_remove(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_destination_probe(vr_model_fs_owner *,bool *exists);
/* Shared verified read-only root evidence; caller retains duplicate on uncertainty. */
vr_model_fs_result vr_model_fs_root_dup(vr_model_fs_owner *,int *owned_readable_root);
vr_model_fs_result vr_model_fs_verify_root_fd(vr_model_fs_owner *,int readable_root);
vr_model_fs_result vr_model_fs_root_path_matches(vr_model_fs_owner *,const char *approved_root,bool cleanup);
vr_model_fs_result vr_model_fs_probe(vr_model_fs_owner *,bool *prior_exists);
vr_model_fs_result vr_model_fs_stage(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_directory(vr_model_fs_owner *,const char *path,size_t len);
/* All parents within exact newly created stage; overwrite only existing
 * exact regular staged file when explicit ordered ZIP duplicate allowed. */
vr_model_fs_result vr_model_fs_file(vr_model_fs_owner *,const char *path,size_t len,bool overwrite);
vr_model_fs_result vr_model_fs_write(vr_model_fs_owner *,const unsigned char *,size_t);
vr_model_fs_result vr_model_fs_sync_close(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_backup(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_promote(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_restore(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_inspect(vr_model_fs_owner *,uint64_t *size);
vr_model_fs_result vr_model_fs_remove_stage(vr_model_fs_owner *);
vr_model_fs_result vr_model_fs_remove_backup(vr_model_fs_owner *);
/* Known failure only: close exact file then remove exact owned stage.
 * For an uncertain owner, all operations including cleanup fail closed. */
vr_model_fs_result vr_model_fs_abort_file(vr_model_fs_owner *);
/* Consumes owner only after confirmed no outstanding stage/backup/file.
 * No blind retry on failed close; retained owner is poisoned. */
vr_model_fs_result vr_model_fs_release(vr_model_fs_owner **);
/* Managed private deployment reader. Same independently provisioned root,
 * lock inode and all-writer/user scope as the exclusive owner, but no
 * V1 write gate. The caller is a trusted native-process owner, not HTTP.
 * The exact direct-child model directory is pinned after LOCK_SH. No
 * acquisition from a request path or from an unqualified deployment. */
typedef struct vr_model_fs_reader vr_model_fs_reader;
vr_model_fs_result vr_model_fs_reader_acquire(const vr_model_fs_root_proof *,
    const char *approved_root,const char *model_name,bool operator_qualified,
    int64_t deadline_ms,const atomic_bool *,vr_model_fs_reader **);
/* Lifetime verify is independent of the completed acquisition's timeout
 * and cancellation. The model path must be exactly approved_root/name. */
vr_model_fs_result vr_model_fs_reader_verify(vr_model_fs_reader *,const char *model_path);
/* Initial *fd must be -1. Returns CLOEXEC duplicate of this exact locked
 * open file description (fd >= 5); trusted child launch must preserve it across exec
 * using its reserved inherited fd, with no LOCK_UN in either process.
 * Parent closes its launch duplicate. Not a standalone capability. */
vr_model_fs_result vr_model_fs_reader_child_lock_dup(vr_model_fs_reader *,
    const char *model_path,int *fd);
/* Call only after exact child reap or when no child was spawned. On
 * uncertainty, keep the owner (and lock) quarantined, never retry close. */
void vr_model_fs_reader_retain_uncertain(vr_model_fs_reader *);
vr_model_fs_result vr_model_fs_reader_release(vr_model_fs_reader **);

#endif
