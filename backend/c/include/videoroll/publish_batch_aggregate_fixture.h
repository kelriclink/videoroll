#ifndef VIDEOROLL_PUBLISH_BATCH_AGGREGATE_FIXTURE_H
#define VIDEOROLL_PUBLISH_BATCH_AGGREGATE_FIXTURE_H
#include <stddef.h>

/* Dormant synthetic display diagnostics for the original pure evaluate and
 * task_state helpers. All marker/status Values are fictional. No target
 * resolution, account/receipt validation, real state transition, admission,
 * retry/cleanup, DB, publication, transport or route. Caller frees JSON. */
typedef struct { const char *data; size_t length; } vr_publish_batch_aggregate_text;
/* Typed fixture envelope {targets:[inert strings],latest:{marker:string},
 * outcomes:Value}; latest typed status wins even if empty/unrecognized. */
int vr_publish_batch_aggregate_label(vr_publish_batch_aggregate_text raw,
    char **json,const char **detail);
/* Fictional array of the four original batch-state labels. Returns a
 * hypothetical display DTO with original status and error labels only. */
int vr_publish_task_aggregate_label(vr_publish_batch_aggregate_text raw,
    char **json,const char **detail);
#endif
