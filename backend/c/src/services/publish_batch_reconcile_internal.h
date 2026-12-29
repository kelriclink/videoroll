#ifndef VR_PUBLISH_BATCH_RECONCILE_INTERNAL_H
#define VR_PUBLISH_BATCH_RECONCILE_INTERNAL_H

#include "videoroll/db.h"
#include <yyjson.h>

enum { MAX_TARGETS = 64 };
typedef struct { char *key[MAX_TARGETS]; size_t count; } target_list;

bool vr_publish_batch_target_keys(yyjson_val *, target_list *, vr_error *);
void vr_publish_batch_free_targets(target_list *);
bool vr_publish_batch_uuid_text(yyjson_val *, char out[37]);
/* The caller must already own the task and receipt ledgers. */
bool vr_publish_batch_reconcile_native(vr_db_transaction *, const char *task,
                                       const char *batch, vr_error *);
bool vr_publish_batch_settle_parent(vr_db_transaction *, const char *task,
                                    const char *batch, yyjson_val *request,
                                    const char *terminal_state, vr_error *);
/* Only the validated exact pair and its terminal batch may be excluded. */
bool vr_task_ownership_blockers_except_batch_waiter(vr_db_transaction *,
    const char *task, const char *workflow, const char *job, const char *terminal,
    char *output, size_t output_capacity, vr_error *);

#endif
