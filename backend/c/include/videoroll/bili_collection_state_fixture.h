#ifndef VIDEOROLL_BILI_COLLECTION_STATE_FIXTURE_H
#define VIDEOROLL_BILI_COLLECTION_STATE_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Dormant Debug-only synthetic public-state projection. No real collection
 * owner, account, credentials, receipt, DB, transport, write or scheduling. */
typedef struct { const char *data; size_t length; } vr_bili_collection_state_text;
typedef struct { bool present; int64_t value; } vr_bili_collection_state_id;
typedef struct {
    vr_bili_collection_state_text state, title, reason; /* reason NULL means None */
    vr_bili_collection_state_id season_id, section_id;
    uint32_t attempts;
    int64_t virtual_due_at;
} vr_bili_collection_state_row;
/* Only the original public_state keys. Caller frees output. */
int vr_bili_collection_state_public(const vr_bili_collection_state_row *row,
    char **json, const char **detail);
/* Typed, fictional already-observed Some branch. No observation or owner
 * check occurs here; this cannot decide whether to create/attach/retry.
 * Output includes public_state and virtual_due_at for fixture comparisons. */
int vr_bili_collection_state_observed(const vr_bili_collection_state_row *row,
    int64_t observed_id, vr_bili_collection_state_text observed_title,
    char **json, const char **detail);
/* Virtual diagnostic only: no real clock, scheduling, state writes or retry. */
int vr_bili_collection_state_defer(const vr_bili_collection_state_row *row,
    vr_bili_collection_state_text reason, int64_t virtual_now,
    char **json, const char **detail);
#endif
