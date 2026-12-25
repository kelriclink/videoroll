#ifndef VIDEOROLL_PUBLISH_PREPARED_ADMISSION_H
#define VIDEOROLL_PUBLISH_PREPARED_ADMISSION_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

/* Internal continuation of the original Rust Prepared boundary, never a
 * wire/request schema. Caller must derive these fields from the original
 * normalization, selected credential fingerprint and approved review,
 * shared-storage/account checks and media probe. No HTTP path supplies
 * these values directly. Until those preparation paths are qualified the
 * existing HTTP guards remain the only active handlers.
 *
 * No credentials, model call, browser, process launch or dispatch is
 * implemented here. It writes durable intents for the existing Worker.
 * The Bilibili tx function does not commit: batch owner must roll back on
 * failure; standalone wrapper commits only after successful response. */
typedef struct {
    const char *key;
    const char *title; /* original Rust part title, empty for implicit P1 */
} vr_publish_prepared_part;
typedef struct {
    const char *task_id, *account_id, *storage_root;
    const char *video_key, *cover_key, *typeid_mode;
    const char *archive_meta_json; /* exact typed ArchiveMeta snapshot */
    const char *video_parts_json;  /* exact serialized original Vec<VideoPart> */
    const char *cookie_fingerprint; /* optional, never cookie bytes */
    vr_publish_prepared_part parts[2];
    size_t part_count;
} vr_bili_prepared_publish;
typedef struct {
    const char *task_id, *platform, *account_id, *video_key, *cover_key;
    const char *metadata_json, *options_json, *storage_root;
    const char *fingerprint; /* exact original canonical social digest */
} vr_social_prepared_publish;
typedef struct {
    const char *platform, *account_id, *metadata_json, *options_json;
    const vr_bili_prepared_publish *bilibili;
} vr_mixed_prepared_target;
typedef struct {
    const char *task_id, *storage_root, *video_key, *cover_key;
    const char *fingerprint; /* exact canonical PublishAllRequest digest */
    vr_mixed_prepared_target targets[4];
    size_t target_count;
} vr_mixed_prepared_publish;

/* parent_workflow must be NULL until automatic-parent lease ownership is implemented. */
int vr_bili_publish_prepared_tx(vr_db_transaction *tx,
    const vr_bili_prepared_publish *input,const char *batch_id,
    bool task_action,const char *parent_workflow,const atomic_bool *cancel,
    char **response,vr_error *error);
int vr_bili_publish_prepared(vr_db_pool *db,
    const vr_bili_prepared_publish *input,const atomic_bool *cancel,
    char **response,vr_error *error);
int vr_social_publish_prepared(vr_db_pool *db,
    const vr_social_prepared_publish *input,const atomic_bool *cancel,
    char **response,vr_error *error);
/* Nonmixed PublishAllRequest uses the original per-target transaction
 * boundary. A future trusted preparer supplies each exact preparation error
 * or successful prepared object; errors are not accepted from HTTP input. */
typedef struct {
    const char *platform;
    const vr_social_prepared_publish *prepared;
    const char *preparation_error;
} vr_social_prepared_outcome;
int vr_social_publish_all_prepared(vr_db_pool *db,const vr_social_prepared_outcome *targets,
    size_t target_count,const atomic_bool *cancel,char **response,vr_error *error);
int vr_mixed_publish_prepared(vr_db_pool *db,
    const vr_mixed_prepared_publish *input,const atomic_bool *cancel,
    char **response,vr_error *error);
#endif
