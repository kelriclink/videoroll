#ifndef VIDEOROLL_MODEL_SNAPSHOT_STAGING_H
#define VIDEOROLL_MODEL_SNAPSHOT_STAGING_H
#include "videoroll/whisper_snapshot_control.h"
#include <stdint.h>
/* Future qualified exclusive operator; no HTTP or concrete FS/network
 * adapter. All effects bound to one opaque ownership transaction. */
typedef enum {
    VR_SNAPSHOT_OP_DONE, VR_SNAPSHOT_OP_NO_EFFECT, VR_SNAPSHOT_OP_UNCERTAIN
} vr_snapshot_op;
typedef struct {
    void *context;
    /* Lock must cover the complete qualified model root/name across all
     * writers (download/upload/delete) and retain directory inode authority.
     * DONE requires tx; NO_EFFECT requires NULL; all else uncertain.
     * The adapter must recheck the real raw/auth/write/operator evidence;
     * for embedding, use vr_snapshot_plan_is_embedding and exact
     * vr_snapshot_plan_embedding_root, revalidate settings generation and
     * root descriptor identity. Never use Whisper root for an embedding plan.
     * All plan/URL/path/buffer arguments are borrowed only for a callback;
     * retained transactions must own copies of any required evidence. */
    vr_snapshot_op (*lock)(void *,const vr_whisper_snapshot_plan *,int64_t,const atomic_bool *,void **tx);
    vr_snapshot_op (*probe)(void *,void *,bool *prior_exists);
    /* exact bound manifest URL and credentials, <=2MiB malloc body; no
     * redirects unless separately qualified, no caller-selected endpoint. */
    vr_snapshot_op (*manifest)(void *,void *,const char *url,int64_t,const atomic_bool *,char **raw,size_t *len);
    vr_snapshot_op (*stage)(void *,void *);
    /* URI and exact member are generated from same immutable plan.
     * remaining is aggregate snapshot budget before this file. */
    vr_snapshot_op (*blob_open)(void *,void *,const char *url,const char *member,size_t member_len,
                                uint64_t remaining,int64_t,const atomic_bool *);
    vr_snapshot_op (*file_create)(void *,void *,const char *path,size_t len);
    /* DONE = positive data length within cap OR zero length with eof.
     * NO_EFFECT/UNCERTAIN never authorizes any returned bytes. */
    vr_snapshot_op (*blob_read)(void *,void *,unsigned char *,size_t cap,size_t *n,bool *eof,int64_t,const atomic_bool *);
    vr_snapshot_op (*file_write)(void *,void *,const unsigned char *,size_t);
    vr_snapshot_op (*file_sync_close)(void *,void *);
    vr_snapshot_op (*blob_close)(void *,void *);
    /* Whole-token moves/removals with exact inode revalidation. NO_EFFECT
     * proves original state unchanged; no generic rename/delete on a path.
     * DONE promotion has moved stage into destination and verified identity. */
    vr_snapshot_op (*backup_move)(void *,void *);
    vr_snapshot_op (*promote)(void *,void *);
    vr_snapshot_op (*restore)(void *,void *);
    vr_snapshot_op (*backup_remove)(void *,void *);
    vr_snapshot_op (*stage_remove)(void *,void *);
    vr_snapshot_op (*inspect_promoted)(void *,void *,uint64_t *size);
    /* Abort just known open blob/file handles; true confirms closed, no
     * changes to directory tokens. False retains entire transaction. */
    bool (*abort_handles)(void *,void *);
    /* Confirm all ownership released and consume tx only on true.
     * All local callbacks must be bounded; no reentry. */
    bool (*unlock)(void *,void *);
} vr_snapshot_staging_ops;
typedef struct {
    unsigned status; /* 200 only after verified promotion/inspection/unlock. */
    const char *detail;
    uint64_t size;
    bool promoted,ownership_uncertain;
    void *retained_tx; /* returned to exclusive operator; no blind retry */
} vr_snapshot_staging_result;
/* Both trusted booleans are independent bootstrap prerequisites. This
 * concrete ordering controller remains compile-disabled by default and
 * private authority absent. Caller zero-initializes result; never reuse
 * a retained/uncertain/promoted result, even when retained_tx is NULL. */
bool vr_whisper_snapshot_stage_execute(const vr_whisper_snapshot_plan *,
    bool operator_qualified,bool shared_writer_lock_qualified,
    const vr_snapshot_staging_ops *,int64_t monotonic_deadline_ms,const atomic_bool *,
    vr_snapshot_staging_result *);
#endif
