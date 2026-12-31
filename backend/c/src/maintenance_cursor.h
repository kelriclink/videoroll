#ifndef VR_MAINTENANCE_CURSOR_H
#define VR_MAINTENANCE_CURSOR_H

#include "videoroll/db.h"

/* Private per-scan keys survive both worker restarts and one-shot CLI ticks.
 * A cursor is only a discovery hint: callers still lock and recheck each row.
 * Keep the transaction result (not a connection) for the compare-and-set. */
typedef struct {
    const char *key;
    vr_db_result *prior;
} vr_scan_cursor;

static inline bool vr_scan_page(vr_db_transaction *tx, vr_scan_cursor *cursor,
                                const char *sql, int n, const char *args[],
                                vr_db_result **rows, vr_error *error) {
    /* A damaged hint must not disable discovery. Keep xmin so the next
     * successfully processed page can replace or remove the stale row. */
    if (!vr_db_transaction_query(tx,
            "SELECT xmin::text,CASE WHEN pg_input_is_valid(value_json->>'stamp','timestamptz')"
            " AND pg_input_is_valid(value_json->>'id','uuid') THEN value_json->>'stamp' END,"
            " value_json->>'id' FROM app_settings WHERE key=$1",
            1, &cursor->key, &cursor->prior, error)) return false;
    args[n] = vr_db_result_value(cursor->prior, 0, 1, NULL);
    args[n+1] = args[n] ? vr_db_result_value(cursor->prior, 0, 2, NULL) : NULL;
    return vr_db_transaction_query(tx, sql, n+2, args, rows, error);
}

/* Fetch one lookahead row but never process it. Advance over confirmed skips
 * and deferrals too; on the last page remove the hint to wrap next tick.
 * A concurrent winner supersedes this page, never move its cursor back. */
static inline bool vr_scan_advance(const vr_scan_cursor *cursor, vr_db_pool *pool,
                                   const vr_db_result *rows, size_t limit, size_t stamp, size_t id,
                                   vr_error *error) {
    const char *version = vr_db_result_value(cursor->prior, 0, 0, NULL);
    bool more = vr_db_result_rows(rows) > limit;
    if (!more && !version) return true;
    const char *args[] = {cursor->key, version,
        more ? vr_db_result_value(rows, limit-1, stamp, NULL) : NULL,
        more ? vr_db_result_value(rows, limit-1, id, NULL) : NULL};
    const char *sql = !more ? "DELETE FROM app_settings WHERE key=$1 AND xmin::text=$2" :
        version ? "UPDATE app_settings SET value_json=jsonb_build_object('stamp',$3::text,'id',$4::text),"
                  " updated_at=now() WHERE key=$1 AND xmin::text=$2" :
                  "INSERT INTO app_settings(key,value_json) SELECT $1,jsonb_build_object('stamp',$3::text,'id',$4::text)"
                  " WHERE $2::text IS NULL ON CONFLICT(key) DO NOTHING";
    vr_db_transaction *tx = NULL;
    vr_db_result *setup = NULL, *saved = NULL;
    if (!vr_db_transaction_begin(pool, &tx, error)) return false;
    bool ok = vr_db_transaction_query(tx,
        "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','3s',true)",
        0, NULL, &setup, error) && vr_db_transaction_query(tx, sql, more ? 4 : 2, args, &saved, error);
    vr_db_result_free(setup);
    vr_db_result_free(saved);
    if (!ok) {vr_db_transaction_rollback(tx);return false;}
    return vr_db_transaction_commit(tx, error);
}

#endif
