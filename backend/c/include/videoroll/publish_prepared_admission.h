#ifndef VIDEOROLL_PUBLISH_PREPARED_ADMISSION_H
#define VIDEOROLL_PUBLISH_PREPARED_ADMISSION_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Internal continuation of the original Rust Prepared boundary, never a
 * wire/request schema. Caller must derive these fields from the original
 * normalization, selected credential fingerprint and approved review,
 * media references, and the checks required by the issuing API. No HTTP
 * path supplies these values directly. The V1 Bilibili preparation path
 * calls this boundary for the direct route and the single-task action.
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

/* Public caller-owned transaction always requires parent_workflow=NULL.
 * The separate gated automatic mixed admission owns the private locked proof. */
int vr_bili_publish_prepared_tx(vr_db_transaction *tx,
    const vr_bili_prepared_publish *input,const char *batch_id,
    bool task_action,const char *parent_workflow,const atomic_bool *cancel,
    char **response,vr_error *error);
/* New direct-only private gate. Callback occurs after original prior
 * receipt and task/batch/occupation checks, before first legacy pin or
 * new write. No implicit task-action batch or automatic parent. */
typedef int (*vr_bili_direct_locked_check)(void *,vr_db_transaction *,const vr_bili_prepared_publish *,
    const char *batch,const atomic_bool *,vr_error *);
int vr_bili_direct_locked_context_valid_draft(vr_bili_direct_locked_check,void *,vr_db_transaction *,
    const vr_bili_prepared_publish *,const char *batch,const atomic_bool *,vr_error *);
int vr_bili_publish_prepared_tx_locked_draft(vr_db_transaction *,const vr_bili_prepared_publish *,
    const char *batch,vr_bili_direct_locked_check,void *,const atomic_bool *,char **,vr_error *);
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
/* Exact claimed Rust WorkItem identity; never a wire/request DTO or proof
 * by itself. Automatic admission locks current task, workflow, generation
 * and publish job lease before any exclusion. Hard-off unless independently
 * reviewed automatic admission compile gate is enabled. Caller still must
 * qualify original target/media/review preparation. No Worker/dispatch. */
typedef struct {
    const char *task_id,*workflow_id,*job_id,*stage,*lease_token;
    int32_t generation;
} vr_publish_auto_parent;
int vr_mixed_publish_prepared_auto(vr_db_pool *db,const vr_mixed_prepared_publish *input,
    const vr_publish_auto_parent *parent,const atomic_bool *cancel,char **response,vr_error *error);
/* Qualified new lane only: exact prepared values under the owning final
 * transaction, before its first new write (manual replay unaffected).
 * Exactly one mixed/social input, parent only for automatic mixed.
 * No callback may use the pool or perform provider/process work here. */
typedef int (*vr_publish_locked_check)(void *,vr_db_transaction *,
    const vr_mixed_prepared_publish *,const vr_social_prepared_publish *,const vr_publish_auto_parent *,
    const atomic_bool *,vr_error *);
/* Implemented by the private prepared bridge only; used under the
 * locked compile gate to reject arbitrary callback/context. */
int vr_publish_locked_context_valid_draft(vr_publish_locked_check,void *,const char *task,const atomic_bool *,vr_error *);
int vr_mixed_publish_prepared_locked_draft(vr_db_pool *,const vr_mixed_prepared_publish *,
    const vr_publish_auto_parent *,vr_publish_locked_check,void *,const atomic_bool *,char **,vr_error *);
int vr_social_publish_prepared_locked_draft(vr_db_pool *,const vr_social_prepared_publish *,
    vr_publish_locked_check,void *,const atomic_bool *,char **,vr_error *);
int vr_social_publish_all_prepared_locked_draft(vr_db_pool *,const vr_social_prepared_outcome *,size_t,
    vr_publish_locked_check,void *,const atomic_bool *,char **,vr_error *);
#endif
