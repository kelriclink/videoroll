#ifndef VIDEOROLL_MAINTENANCE_CLEANUP_FIXTURE_H
#define VIDEOROLL_MAINTENANCE_CLEANUP_FIXTURE_H
/* TEST-ONLY draft; never link into the HTTP or Worker executable. */
#include "videoroll/db.h"
#include "videoroll/workdir_cleanup_lock.h"
#include <stdatomic.h>
#define VR_CLEANUP_PAGE 128U
#define VR_CLEANUP_KEYS 1000U
typedef struct {
    char id[37],updated[80];bool has_rows;
} vr_cleanup_page_row;
typedef struct {size_t count;vr_cleanup_page_row rows[VR_CLEANUP_PAGE];} vr_cleanup_page;
typedef enum {VR_CLEANUP_HOLD,VR_CLEANUP_LEGACY_SNAPSHOT,VR_CLEANUP_NATIVE_SNAPSHOT} vr_cleanup_key_kind;
typedef struct {char *key;bool explicit_row;vr_cleanup_key_kind kind;} vr_cleanup_key;
typedef struct {
    bool parent_selected,parent_terminal,parent_busy,native_batch_safe,reference_fence_observed;
    size_t assets,subtitles,count;
    vr_cleanup_key keys[VR_CLEANUP_KEYS];
} vr_cleanup_task_plan;
/* Exact bounded DB page/rollback-only plan; no permission to mutate even
 * when reference_fence_observed=true. Return false on cap/invalid/SQL. */
bool vr_cleanup_fixture_page(vr_db_pool *,const char *after_time,const char *after_id,
                             const atomic_bool *,vr_cleanup_page *,vr_error *);
bool vr_cleanup_fixture_task(vr_db_pool *,const char *task,const char *const orphan_keys[],
                             size_t orphan_count,const atomic_bool *,vr_cleanup_task_plan *,vr_error *);
void vr_cleanup_fixture_task_clear(vr_cleanup_task_plan *);

/* Workdir receipt projection with injected synthetic outcomes only.
 * Never call a filesystem operation from this function. */
typedef enum {VR_CLEANUP_DIR_DELETED,VR_CLEANUP_DIR_MISSING,VR_CLEANUP_DIR_CHANGED,
              VR_CLEANUP_DIR_UNSAFE,VR_CLEANUP_DIR_ERROR} vr_cleanup_dir_result;
typedef bool (*vr_cleanup_dir_virtual)(const char *,uint64_t,vr_cleanup_dir_result *,void *);
bool vr_cleanup_fixture_workdir_receipt(const char *before,const char *after,
    vr_cleanup_dir_virtual,void *,const atomic_bool *,char **json,vr_error *);

/* Reversible, non-production fixture file staging. Root is bound to
 * private operator authority, never caller-selected. */
typedef struct vr_cleanup_fixture_fs vr_cleanup_fixture_fs;
typedef struct vr_cleanup_operator_authority vr_cleanup_operator_authority;
typedef enum {VR_CLEANUP_SCOPE_TERMINAL,VR_CLEANUP_SCOPE_WORKDIR} vr_cleanup_scope_kind;
/* Authority is unavailable in this source draft: only future exclusive
 * supervisor may mint the exact private root/db/quiescence identity. No
 * caller-selected root, marker, environment or bool can grant authority. */
bool vr_cleanup_fixture_fs_bind_draft(vr_db_pool *,const vr_cleanup_operator_authority *,
    vr_cleanup_scope_kind,vr_cleanup_fixture_fs **,const char **root,vr_error *);
bool vr_cleanup_fixture_workdir_candidate_root_draft(vr_cleanup_fixture_fs *,vr_db_pool *,vr_db_transaction *,const char *,int,vr_error *);
bool vr_cleanup_fixture_scope_db_verify_draft(vr_cleanup_fixture_fs *,vr_db_pool *,vr_error *);
bool vr_cleanup_fixture_scope_verify_draft(vr_cleanup_fixture_fs *,vr_db_pool *,vr_cleanup_scope_kind,vr_error *);
bool vr_cleanup_fixture_db_identity_tx_draft(vr_cleanup_fixture_fs *,vr_db_pool *,vr_db_transaction *,vr_error *);
bool vr_cleanup_fixture_producer_fence_draft(vr_db_pool *,vr_cleanup_fixture_fs *,vr_db_transaction *,
    vr_cleanup_scope_kind,const atomic_bool *,vr_error *);
bool vr_cleanup_fixture_fence_lease_draft(vr_cleanup_fixture_fs *,vr_db_transaction *,const char *owner,vr_error *);
bool vr_cleanup_fixture_fence_owned_draft(vr_cleanup_fixture_fs *,vr_db_transaction *,vr_error *);
void vr_cleanup_fixture_scope_hold_draft(vr_cleanup_fixture_fs *);
bool vr_cleanup_fixture_scope_lease_matches_draft(vr_cleanup_fixture_fs *,vr_db_pool *,const char *,vr_error *);
bool vr_cleanup_fixture_scope_note_lease_draft(vr_cleanup_fixture_fs *,const char *owner,vr_error *);
bool vr_cleanup_fixture_scope_release_confirmed_draft(vr_cleanup_fixture_fs *,const char *owner,vr_error *);
void vr_cleanup_fixture_scope_hold_lease_draft(vr_cleanup_fixture_fs *,const char *owner);
int vr_workdir_cleanup_acquire_owned_draft(vr_db_pool *,vr_cleanup_fixture_fs *,vr_workdir_cleanup_lease *,const char **,bool *uncertain,vr_error *);
bool vr_workdir_cleanup_release_owned_draft(vr_db_pool *,vr_cleanup_fixture_fs *,vr_workdir_cleanup_lease *,vr_error *);
bool vr_cleanup_fixture_fence_commit_begin_draft(vr_cleanup_fixture_fs *,vr_db_transaction *,vr_error *);
bool vr_cleanup_fixture_fence_commit_end_draft(vr_cleanup_fixture_fs *,bool committed,vr_error *);
void vr_cleanup_fixture_fence_rollback_draft(vr_cleanup_fixture_fs *,vr_db_transaction *);
bool vr_cleanup_fixture_fs_close_checked_draft(vr_cleanup_fixture_fs **,vr_error *);
typedef struct vr_cleanup_fixture_stage vr_cleanup_fixture_stage;
bool vr_cleanup_fixture_fs_create(vr_cleanup_fixture_fs **,const char **root,vr_error *);
bool vr_cleanup_fixture_fs_orphans(vr_cleanup_fixture_fs *,const char *task,
    const atomic_bool *,char **keys,size_t *count,vr_error *);
bool vr_cleanup_fixture_stage_key(vr_cleanup_fixture_fs *,const char *key,
    const atomic_bool *,vr_cleanup_fixture_stage **,vr_error *);
bool vr_cleanup_fixture_restore(vr_cleanup_fixture_stage **,vr_error *);
/* Synthetic-only exact quarantine inode finalization after confirmed DB
 * commit; no caller-selected root, never used by a production route. */
bool vr_cleanup_fixture_finalize(vr_cleanup_fixture_stage **,uint64_t *released,vr_error *);
/* Exact generated synthetic marker used by the isolated DB fixture; not
 * a production capability. */
const char *vr_cleanup_fixture_fs_marker(const vr_cleanup_fixture_fs *);
void vr_cleanup_fixture_stage_hold(vr_cleanup_fixture_stage **);
void vr_cleanup_fixture_fs_close(vr_cleanup_fixture_fs **);
typedef struct {
    bool committed,commit_uncertain,rollback_incomplete,finalize_incomplete;
    size_t matched_assets,matched_subtitles,deleted_assets,deleted_subtitles,deleted_objects,native_objects,retained;
    uint64_t deleted_bytes;
} vr_cleanup_fixture_receipt;
int vr_cleanup_production_gate(bool terminal,bool explicitly_enabled,const char **detail);
bool vr_cleanup_fixture_terminal_acquire(vr_db_pool *,vr_cleanup_fixture_fs *,char owner[96],vr_error *);
bool vr_cleanup_fixture_terminal_release(vr_db_pool *,vr_cleanup_fixture_fs *,const char *owner,vr_error *);
bool vr_cleanup_fixture_pending(vr_db_transaction *,vr_cleanup_fixture_fs *,const char *owner,const char *task,const char *key,vr_error *);
bool vr_cleanup_fixture_db_marker(vr_db_pool *,vr_cleanup_fixture_fs *,vr_error *);
bool vr_cleanup_fixture_execute_workdir(vr_db_pool *,vr_cleanup_fixture_fs *,const atomic_bool *,char **receipt,vr_error *);
bool vr_cleanup_fixture_execute_task(vr_db_pool *,vr_cleanup_fixture_fs *,const char *owner,const char *task,
    const atomic_bool *,vr_cleanup_fixture_receipt *,vr_error *);
#endif
