#ifndef VIDEOROLL_MODEL_ZIP_OWNED_EXTRACT_H
#define VIDEOROLL_MODEL_ZIP_OWNED_EXTRACT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
/* No decoder/FS operator implemented. One exact sealed spool/root/name
 * worker owns transaction for all callbacks. Raw name bytes and decoded
 * UTF8 must come from qualified ZIP central/local/Unicode extras decoder,
 * not a libzip C-string projection. Borrowed spans valid until next call. */
typedef struct {
    const unsigned char *raw_name;size_t raw_len;
    const char *decoded_name;size_t decoded_len;
    uint64_t local_offset,compressed_size,size;
    uint32_t crc,unix_mode;
    uint16_t method,flags;
    bool directory,has_unix_mode,metadata_verified;
} vr_zip_owned_metadata;
typedef enum {
    VR_ZIP_OWNED_DONE,VR_ZIP_OWNED_NO_EFFECT,VR_ZIP_OWNED_UNCERTAIN
} vr_zip_owned_op;
typedef struct {
    void *context;
    /* Verify sealed spool identity/length/revision, exclusive root/name
     * owner across upload/delete/download and absent destination. */
    vr_zip_owned_op (*verify)(void *,void *,uint64_t wire_bytes,bool *prior_exists);
    vr_zip_owned_op (*archive_open)(void *,void *,size_t *count);
    vr_zip_owned_op (*metadata)(void *,void *,size_t index,vr_zip_owned_metadata *);
    vr_zip_owned_op (*stage_create)(void *,void *);
    vr_zip_owned_op (*directory_create)(void *,void *,const char *rel);
    /* Exact staged regular file create/truncate (duplicate ordered Rust
     * semantics); never follow a symlink, replace another type or escape. */
    vr_zip_owned_op (*file_create)(void *,void *,const char *rel);
    /* Index is bound to exact second-pass metadata just verified by
     * controller and same sealed archive; validate central/local
     * consistency and exact member revision again here. */
    vr_zip_owned_op (*member_open)(void *,void *,size_t index);
    vr_zip_owned_op (*member_read)(void *,void *,unsigned char *,size_t cap,size_t *n,bool *eof,int64_t,const atomic_bool *);
    vr_zip_owned_op (*file_write)(void *,void *,const unsigned char *,size_t);
    vr_zip_owned_op (*member_close)(void *,void *);
    vr_zip_owned_op (*file_sync_close)(void *,void *);
    vr_zip_owned_op (*archive_close)(void *,void *);
    /* No-replace destination install confirmed on exact inode, same
     * mount, directory sync; no overwrite/deletion of existing model. */
    vr_zip_owned_op (*install)(void *,void *);
    vr_zip_owned_op (*inspect_installed)(void *,void *,uint64_t *);
    /* Abort known handles and remove exact private staging only; never
     * remove installed destination; bounded cleanup independent of cancel. */
    bool (*abort)(void *,void *,bool stage_created);
    /* Remove exact spool and release writer lock. Consumes tx ONLY true.
     * All callbacks bounded under real monotonic authority; unknown effect
     * requires retention, never blind retry. */
    bool (*release)(void *,void *);
} vr_zip_owned_extract_ops;
typedef struct {
    unsigned status;const char *detail;uint64_t logical_bytes;
    bool installed,ownership_uncertain;
} vr_zip_owned_extract_result;
/* Future B107 operator transfers its exact sealed spool transaction; on
 * confirmed release sets *tx=NULL. Unknown effects retain original tx and
 * lock; caller must poison owner domain. All inputs borrowed; tx owns its
 * own evidence copies. Caller zero-initializes result; retained/installed
 * evidence never overwritten. No arbitrary path or process invocation. */
bool vr_zip_owned_extract(bool operator_qualified,bool common_writer_lock,
    void **tx,uint64_t wire_bytes,const vr_zip_owned_extract_ops *,int64_t deadline,
    const atomic_bool *,vr_zip_owned_extract_result *);
#endif
