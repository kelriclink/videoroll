#include "videoroll/outbox_dispatch_native.h"
#include "videoroll/outbox_batch_finished.h"

#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 32
#define PAGES_PER_TICK 2
#define UUID_TEXT_SIZE 37
#define TIME_TEXT_SIZE 128
#define STRINGIFY_VALUE(v) #v
#define STRINGIFY(v) STRINGIFY_VALUE(v)

/* Explicit C allowlist, not a task-name prefix match. An orphan has no task
 * to lock and cannot be settled by the consumer; leave it for reconciliation.
 * The first page fixes the due cutoff. Keyset pagination (not OFFSET) is
 * stable even when a concurrent tick removes an earlier entry or the worker
 * defers it. Each page occupies only one bounded, read-only result. */
static const char select_sql[] =
    "SELECT e.id::text,e.available_at::text,c.due::text FROM outbox_events e"
    " CROSS JOIN (SELECT COALESCE($1::timestamptz,now()) AS due) c"
    " WHERE e.status='native_pending' AND e.task_name='rust.publish.batch_finished'"
    " AND e.available_at<=c.due"
    " AND ($2::timestamptz IS NULL OR (e.available_at,e.id)>($2::timestamptz,$3::uuid))"
    " AND EXISTS(SELECT 1 FROM publish_batches b JOIN tasks t ON t.id=b.task_id"
    " WHERE b.id::text=e.aggregate_id) ORDER BY e.available_at,e.id LIMIT " STRINGIFY(PAGE_SIZE);

/* Per-loop read cursor only. A new thread or DB starts from the queue head;
 * correctness never depends on the cursor surviving a worker restart. */
static _Thread_local struct {
    uintptr_t db_identity;
    bool active;
    char due[TIME_TEXT_SIZE];
    char available[TIME_TEXT_SIZE];
    char id[UUID_TEXT_SIZE];
} sweep;

static bool copy_value(vr_db_result *page, size_t row, size_t col, char *dst, size_t cap) {
    size_t len;
    const char *src = vr_db_result_value(page, row, col, &len);
    if (!src || len >= cap) return false;
    memcpy(dst, src, len + 1);
    return true;
}

static bool select_page(vr_db_pool *db, const char *const cursor[],
                        char due[TIME_TEXT_SIZE], char available[TIME_TEXT_SIZE],
                        char ids[PAGE_SIZE][UUID_TEXT_SIZE], size_t *count, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *settings = NULL, *page = NULL;
    if (!vr_db_transaction_begin(db, &tx, error)) return false;
    bool ok = vr_db_transaction_query(tx,
        "SELECT set_config('statement_timeout','1s',true),set_config('lock_timeout','250ms',true)",
        0, NULL, &settings, error) &&
        vr_db_transaction_query(tx, select_sql, 3, cursor, &page, error);
    if (ok) {
        *count = vr_db_result_rows(page);
        ok = *count <= PAGE_SIZE;
        if (ok && *count) {
            ok = copy_value(page, 0, 2, due, TIME_TEXT_SIZE) &&
                 copy_value(page, *count - 1, 1, available, TIME_TEXT_SIZE);
            for (size_t i = 0; ok && i < *count; ++i) {
                ok = copy_value(page, i, 0, ids[i], UUID_TEXT_SIZE);
            }
        }
        if (!ok) vr_error_set(error, VR_ERROR_INTERNAL, "invalid native outbox page");
    }
    vr_db_result_free(settings);
    vr_db_result_free(page);
    if (ok) return vr_db_transaction_commit(tx, error);
    vr_db_transaction_rollback(tx);
    return false;
}

bool vr_outbox_dispatch_native_tick_until_stopped(vr_db_pool *db, const volatile sig_atomic_t *stopping,
                                                 bool *worked, vr_error *error) {
    char due[TIME_TEXT_SIZE], available[TIME_TEXT_SIZE], ids[PAGE_SIZE][UUID_TEXT_SIZE];
    vr_error first = {0};
    bool failed = false;

    if (worked) *worked = false;
    if (!db || !worked) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "missing native dispatcher argument");
        return false;
    }
    const char *mode = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    if (!mode || strcmp(mode, "true") != 0) {
        sweep.active = false;
        vr_error_set(error, VR_ERROR_CONFLICT, "outbox dispatch requires native-only mode");
        return false;
    }

    if (sweep.db_identity != (uintptr_t)db) {
        sweep.db_identity = (uintptr_t)db;
        sweep.active = false;
    }
    for (size_t p = 0; p < PAGES_PER_TICK; ++p) {
        if (stopping && *stopping) break;
        const char *cursor[3] = {sweep.active ? sweep.due : NULL,
                                 sweep.active ? sweep.available : NULL,
                                 sweep.active ? sweep.id : NULL};
        size_t count = 0;
        vr_error candidate_error = {0};
        if (!select_page(db, cursor, due, available, ids, &count, &candidate_error)) {
            if (!failed) first = candidate_error;
            failed = true;
            break;
        }
        /* The page transaction is over: no query/lease is held when the
         * handler acquires its own transaction, even with a singleton pool. */
        for (size_t i = 0; i < count; ++i) {
            if (stopping && *stopping) goto done;
            /* Only the consumer locks and settles the event, rechecking
             * eligibility in task -> batch -> event order. */
            vr_error_clear(&candidate_error);
            if (!vr_outbox_batch_finished(db, ids[i], worked, &candidate_error)) {
                if (!failed) first = candidate_error;
                failed = true;
            } else if (*worked) {
                sweep.active = false;
                goto done;
            }
        }
        sweep.active = count == PAGE_SIZE;
        if (!sweep.active) break;
        strcpy(sweep.due, due);
        strcpy(sweep.available, available);
        strcpy(sweep.id, ids[count - 1]);
    }
done:
    if (failed && error) *error = first;
    else vr_error_clear(error);
    return !failed;
}

bool vr_outbox_dispatch_native_tick(vr_db_pool *db, bool *worked, vr_error *error) {
    return vr_outbox_dispatch_native_tick_until_stopped(db, NULL, worked, error);
}
