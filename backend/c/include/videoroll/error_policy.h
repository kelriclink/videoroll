#ifndef VIDEOROLL_ERROR_POLICY_H
#define VIDEOROLL_ERROR_POLICY_H

#include "videoroll/error.h"
#include <stdbool.h>
#include <errno.h>

typedef enum {
    VR_ACTION_NONE, VR_ACTION_RECONNECT, VR_ACTION_DEFER, VR_ACTION_BACKOFF,
    VR_ACTION_PAUSE, VR_ACTION_ATTEMPT, VR_ACTION_RECONCILE, VR_ACTION_RETURN
} vr_error_action;

/* Only call at a known database boundary. Do not classify arbitrary INTERNAL
 * failures (e.g. codec errors) as database failures. */
static inline void vr_error_mark_database(vr_error *e) {
    if (!e || e->db_fault != VR_DB_FAULT_NONE) return;
    if (e->code == VR_ERROR_LOCK_BUSY) e->db_fault = VR_DB_FAULT_LOCK;
    else if (e->code == VR_ERROR_QUERY_CANCELED) e->db_fault = VR_DB_FAULT_CANCELED;
    else if (e->code == VR_ERROR_INTERNAL || e->code == VR_ERROR_UNAVAILABLE)
        e->db_fault = VR_DB_FAULT_QUERY;
}

static inline bool vr_error_is_database_failure(const vr_error *e) {
    return e && (e->db_fault != VR_DB_FAULT_NONE || e->code == VR_ERROR_QUERY_CANCELED);
}

static inline vr_error_action vr_error_policy(const vr_error *e) {
    if (!e || e->code == VR_ERROR_NONE) return VR_ACTION_NONE;
    if (e->db_fault == VR_DB_FAULT_COMMIT_UNKNOWN) return VR_ACTION_RECONCILE;
    if (e->db_fault == VR_DB_FAULT_CONNECTION) return VR_ACTION_RECONNECT;
    if (e->db_fault == VR_DB_FAULT_LOCK || e->code == VR_ERROR_LOCK_BUSY) return VR_ACTION_BACKOFF;
    if (e->code == VR_ERROR_STOPPING) return VR_ACTION_RETURN;
    if (e->system_errno == ENOSPC || e->system_errno == EDQUOT) return VR_ACTION_PAUSE;
    if (vr_error_is_database_failure(e) || e->code == VR_ERROR_UNAVAILABLE ||
        e->code == VR_ERROR_OUT_OF_MEMORY || e->code == VR_ERROR_RATE_LIMITED) return VR_ACTION_DEFER;
    return VR_ACTION_ATTEMPT;
}

/* Safe transient retry, not a budgeted media retry. The caller must also
 * verify that any external side effects were rolled back. */
static inline bool vr_error_is_retryable(const vr_error *e) {
    /* A generic SQL rejection may be permanent (e.g. constraint failure). */
    if (e && e->db_fault == VR_DB_FAULT_QUERY) return false;
    const vr_error_action action = vr_error_policy(e);
    return action == VR_ACTION_RECONNECT || action == VR_ACTION_DEFER || action == VR_ACTION_BACKOFF;
}
static inline bool vr_error_consumes_attempt(const vr_error *e) {
    return vr_error_policy(e) == VR_ACTION_ATTEMPT;
}
static inline bool vr_error_requires_reconciliation(const vr_error *e) {
    return vr_error_policy(e) == VR_ACTION_RECONCILE;
}
#endif
