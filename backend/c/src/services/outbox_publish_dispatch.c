#include "videoroll/outbox_publish_cleanup_dispatch.h"
#include "videoroll/outbox_publish_cleanup.h"
#include "videoroll/outbox_batch_finished.h"

#include "outbox_publish_cleanup_policy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PAGE_SIZE = 32 };

/* Page in index order, not by attempt count. Revisit failed or deferred
 * rows on a later pass without holding the selector connection. */
#define CANDIDATES " SELECT (e.available_at AT TIME ZONE 'UTC')::text," \
    " (e.created_at AT TIME ZONE 'UTC')::text,e.id::text,(now() AT TIME ZONE 'UTC')::text" \
    " FROM outbox_events e" VR_PUBLISH_CLEANUP_BATCH_JOIN \
    " JOIN tasks t ON t.id=b.task_id" \
    " WHERE e.status='native_pending' AND e.task_name=$2" \
    " AND isfinite(e.available_at) AND isfinite(e.created_at)"
#define PAGE_ORDER " ORDER BY e.available_at,e.created_at,e.id"
static const char first_sql[] = CANDIDATES
    " AND e.available_at<=now() AND e.created_at<=now()" PAGE_ORDER " LIMIT $1::integer";
static const char next_sql[] = CANDIDATES
    " AND e.available_at<=($6::timestamp AT TIME ZONE 'UTC')"
    " AND e.created_at<=($6::timestamp AT TIME ZONE 'UTC')"
    " AND (e.available_at,e.created_at,e.id) >"
    " ($3::timestamp AT TIME ZONE 'UTC',$4::timestamp AT TIME ZONE 'UTC',$5::uuid)"
    PAGE_ORDER " LIMIT $1::integer";

bool vr_outbox_publish_native_only(void) {
    const char *value = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    return value && !strcmp(value, "true");
}

bool vr_outbox_publish_cleanup_enabled(void) {
    const char *gate = getenv("VIDEOROLL_V2_C_PUBLISH_CLEANUP");
    return gate && !strcmp(gate,"true") && vr_outbox_publish_native_only();
}

static bool page(vr_db_pool *db, const vr_publish_outbox_cursor *c, const char *task_name,
                 vr_db_result **rows, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *settings = NULL;
    char limit[8];
    (void)snprintf(limit, sizeof(limit), "%d", PAGE_SIZE);
    const char *params[] = {limit, task_name, c->available_at, c->created_at, c->event_id, c->cutoff};
    const bool resume = c->event_id[0] != '\0';
    if (!vr_db_transaction_begin(db, &tx, error)) return false;
    bool configured = vr_db_transaction_query(tx,
        "SELECT set_config('statement_timeout','2s',true),set_config('lock_timeout','250ms',true),"
        " set_config('DateStyle','ISO, YMD',true)", 0, NULL, &settings, error);
    vr_db_result_free(settings);
    if (!configured || !vr_db_transaction_query(tx, resume ? next_sql : first_sql,
                                                 resume ? 6 : 2, params, rows, error)) {
        vr_db_transaction_rollback(tx);
        return false;
    }
    return vr_db_transaction_commit(tx, error);
}

static bool capture(const vr_db_result *rows, size_t row, size_t col, char *out, size_t cap) {
    size_t count = 0U;
    const char *s = vr_db_result_value(rows, row, col, &count);
    if (!s || !count || count >= cap) return false;
    memcpy(out, s, count);
    out[count] = '\0';
    return true;
}

typedef bool (*consumer)(vr_db_pool *, const char *, bool *, vr_error *);

static bool tick(vr_db_pool *db, vr_publish_outbox_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error,
    const char *task_name, consumer consume) {
    if (acknowledged) *acknowledged = 0U;
    if (!db || !cursor || !acknowledged) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "missing publication outbox dispatch argument");
        return false;
    }
    vr_error_clear(error);
    if (!vr_outbox_publish_native_only() || (stopping && *stopping)) return true;
    vr_db_result *rows = NULL;
    if (!page(db, cursor, task_name, &rows, error)) {
        vr_db_result_free(rows);
        return false;
    }
    const size_t count = vr_db_result_rows(rows);
    if (count && !cursor->event_id[0] &&
        !capture(rows, 0U, 3U, cursor->cutoff, sizeof(cursor->cutoff))) {
        vr_db_result_free(rows);
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid publication outbox cutoff");
        return false;
    }
    bool ok = true;
    size_t i = 0U;
    for (; i < count && !(stopping && *stopping); ++i) {
        vr_publish_outbox_cursor next = *cursor;
        if (!capture(rows, i, 0U, next.available_at, sizeof(next.available_at)) ||
            !capture(rows, i, 1U, next.created_at, sizeof(next.created_at)) ||
            !capture(rows, i, 2U, next.event_id, sizeof(next.event_id))) {
            if (ok) vr_error_set(error, VR_ERROR_INTERNAL, "invalid publication outbox cursor");
            ok = false;
            break;
        }
        *cursor = next;
        bool ack = false;
        vr_error item = {0};
        if (!consume(db, next.event_id, &ack, &item)) {
            /* No immediate retry; the next sweep reads the durable row again. */
            if (ok && error) *error = item;
            ok = false;
        } else if (ack) ++*acknowledged;
    }
    if (i == count && count < PAGE_SIZE) *cursor = (vr_publish_outbox_cursor){0};
    vr_db_result_free(rows);
    return ok;
}

bool vr_outbox_publish_cleanup_tick(vr_db_pool *db, vr_publish_cleanup_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error) {
    if (!vr_outbox_publish_cleanup_enabled()) {
        if (acknowledged) *acknowledged=0;
        vr_error_set(error,VR_ERROR_CONFLICT,"publish cleanup requires VIDEOROLL_V2_C_PUBLISH_CLEANUP=true and native-only mode");
        return false;
    }
    return tick(db, cursor, stopping, acknowledged, error, "rust.publish.cleanup", vr_outbox_publish_cleanup);
}

bool vr_outbox_batch_finished_tick(vr_db_pool *db, vr_publish_outbox_cursor *cursor,
    const volatile sig_atomic_t *stopping, size_t *acknowledged, vr_error *error) {
    return tick(db, cursor, stopping, acknowledged, error, "rust.publish.batch_finished", vr_outbox_batch_finished);
}
