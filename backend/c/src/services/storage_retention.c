#include "videoroll/storage_retention.h"
#include "../maintenance_cursor.h"
#include "storage_retention_sql.h"
#include "storage_release.inc"

/* Keep page discovery and the locked, fresh-snapshot decision identical.
 * $1 anchors both age cutoffs; $2 is failed seconds, $3 is published days. */
#define BASE_ELIGIBLE \
    " FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id" \
    " WHERE t.runtime_owner='rust' AND isfinite(t.updated_at) AND $2::bigint>=3600" \
    " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id" \
    " AND e.kind='storage.cleanup_scheduled')" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows other WHERE other.task_id=t.id" \
    " AND other.id<>w.id AND other.state IN ('running','paused','unknown'))"
#define RETENTION_DUE \
    " $3::bigint>0 AND t.updated_at<=$1::timestamptz-($3::bigint*interval '86400 seconds')"
#define TERMINAL_DUE BASE_ELIGIBLE \
    " AND w.state IN ('failed','canceled') AND ((t.status::text='failed'" \
    " AND t.updated_at<=$1::timestamptz-($2::bigint*interval '1 second'))" \
    " OR (t.status::text='canceled' AND t.stopped_status IS NULL AND" RETENTION_DUE "))"
#define PUBLISHED_DUE BASE_ELIGIBLE \
    " AND t.status::text='published' AND" RETENTION_DUE \
    " AND (w.state='succeeded' OR (w.state='failed' AND w.current_stage='cleanup' AND EXISTS(" \
    " SELECT 1 FROM vr2_jobs p WHERE p.workflow_id=w.id AND p.stage='publish' AND p.state='succeeded'" \
    " AND p.result->'confirmed'='true'::jsonb AND jsonb_typeof(COALESCE(NULLIF(p.result->'bvid','null'::jsonb)," \
    " p.result->'external_id'))='string' AND NULLIF(COALESCE(p.result->>'bvid',p.result->>'external_id'),'') IS NOT NULL)))" \
    " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE ((r.owner_type='workflow' AND r.owner_id=w.id)" \
    " OR (r.owner_type='task' AND r.owner_id=t.id)) AND (r.storage_key LIKE 'v2/%' OR EXISTS(" \
    " SELECT 1 FROM assets a JOIN storage_objects o USING(storage_key) WHERE a.task_id=t.id" \
    " AND a.storage_key=r.storage_key AND a.sha256=o.checksum_sha256 AND a.size_bytes=o.size_bytes" \
    " AND a.kind::text IN ('audio_wav','segments_json','cover_image','subtitle_srt','subtitle_ass','video_raw','metadata_json'))))" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_jobs j WHERE j.task_id=t.id AND j.state IN ('pending','running','awaiting','unknown'))" \
    " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=t.id AND (d.status IN ('queued','preparing'," \
    " 'synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested') OR (d.status IN" \
    " ('paused','preview_ready','needs_review') AND d.updated_at>now()-interval '7 days')))" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.task_id=t.id AND p.state<>'published')" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_social_publish_intents s WHERE s.task_id=t.id AND s.state<>'published')"
#define SAME_ROW " AND t.id=$4::uuid AND w.id=$5::uuid AND t.status::text=$6"

/* Parent locks prevent new FK-backed work. Pin existing evidence as well:
 * a parent lock alone does not stop an UPDATE of a child state. Compare
 * the visible and locked counts in one snapshot; contention defers one
 * candidate rather than reading an older version or blocking the page. */
#define PIN(table) \
    " (SELECT count(*) FROM (SELECT 1 FROM " table " WHERE task_id=$1::uuid LIMIT 4097) visible)" \
    " = (SELECT count(*) FROM (SELECT 1 FROM " table " WHERE task_id=$1::uuid LIMIT 4096 FOR SHARE SKIP LOCKED) pinned)"
static const char pin_evidence[] =
    "SELECT" PIN("vr2_workflows") " AND" PIN("vr2_jobs") " AND" PIN("publish_batches")
    " AND" PIN("publish_jobs") " AND" PIN("vr2_social_publish_intents")
    " AND" PIN("vr2_bilibili_p2_appends") " AND" PIN("dubbing_jobs") " AND" PIN("assets");
#undef PIN

static bool begin(vr_db_pool *db, vr_db_transaction **tx, vr_error *error) {
    vr_db_result *r = NULL;
    bool ok = vr_db_transaction_begin(db, tx, error) && vr_db_transaction_query(*tx,
        "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','3s',true),"
        "set_config('idle_in_transaction_session_timeout','5s',true)", 0, NULL, &r, error);
    vr_db_result_free(r);
    return ok;
}

static bool snapshot(vr_db_pool *db, const char *sql, int n, const char *const args[],
                     vr_db_result **rows, vr_error *error) {
    vr_db_transaction *tx = NULL;
    bool ok = begin(db, &tx, error) && vr_db_transaction_query(tx, sql, n, args, rows, error);
    return tx && vr_db_transaction_rollback_checked(tx) && ok;
}

static bool reconcile(vr_db_pool *db, const char *const args[], bool published,
                      const volatile sig_atomic_t *stop, vr_retention_stats *stats, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    bool due = false, ok = false;
    uint64_t released = 0, kept = 0;
    if (!begin(db, &tx, error)) goto done;
    /* Lock the parent first, excluding new FK-backed work. Then lock this
     * original workflow, never a substitute generation selected by task. */
    const char *locks[] = {
        "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE SKIP LOCKED",
        "SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE SKIP LOCKED"
    };
    for (size_t i = 0; i < 2; ++i) {
        if (!vr_db_transaction_query(tx, locks[i], 1, args+3+i, &r, error)) goto done;
        if (!row_shape(r, 1, 1)) goto defer;
        vr_db_result_free(r);
        r = NULL;
    }
    if (!scalar(tx, pin_evidence, 1, args+3, &due, error)) goto done;
    if (!due) goto defer;
    if (strcmp(args[5], "failed")) {
        /* Published/canceled releases always require a positive, existing
         * policy. A deletion or edit since discovery must not shorten it. */
        if (!vr_db_transaction_query(tx, "SELECT key FROM app_settings WHERE key='storage.retention' FOR SHARE",
                                     0, NULL, &r, error)) goto done;
        if (!row_shape(r, 1, 1)) goto defer;
        vr_db_result_free(r);
        r = NULL;
        if (!scalar(tx, VR_STORAGE_RETENTION_CTE " SELECT days=$1::bigint AND days>0 FROM parsed",
                    1, args+2, &due, error)) goto done;
        if (!due) goto defer;
    }
    if (!scalar(tx, published ? "SELECT EXISTS(SELECT 1" PUBLISHED_DUE SAME_ROW ")"
                              : "SELECT EXISTS(SELECT 1" TERMINAL_DUE SAME_ROW ")",
                6, args, &due, error)) goto done;
    if (!due || (stop && *stop)) goto defer;
    if (!schedule(tx, args[3], args[4], 3600, true, NULL, stop, &released, &kept, error)) {
        if (error->code != VR_ERROR_NONE) goto done;
        goto defer;
    }
    if (stop && *stop) goto defer;
    /* A failed COMMIT may have succeeded server-side. End this pass; only
     * a later discovery with no cleanup_scheduled event may retry. */
    if (!vr_db_transaction_commit(tx, error)) return false;
    if (published) ++stats->published;
    else ++stats->terminal;
    return true;
defer:
    ++stats->deferred;
    ok = true;
done:
    vr_db_result_free(r);
    return tx && vr_db_transaction_rollback_checked(tx) && ok;
}

#define PAGE(stamp, due) "SELECT t.id::text,w.id::text,t.status::text," stamp due \
    " AND ($4::timestamptz IS NULL OR (" stamp ",w.id)>($4,$5::uuid)) ORDER BY " stamp ",w.id LIMIT 51"
bool vr_storage_retention_tick(vr_db_pool *db, uint64_t failed_seconds,
                               const volatile sig_atomic_t *stop, vr_retention_stats *stats,
                               vr_error *error) {
    if (!db || !stats || !error || failed_seconds < 3600 || failed_seconds > 3650ULL*86400ULL) return false;
    *stats = (vr_retention_stats){0};
    vr_db_result *policy = NULL, *rows = NULL;
    vr_scan_cursor cursors[] = {{.key="maintenance.scan.retention_terminal"},
                                {.key="maintenance.scan.retention_published"}};
    bool ok = false;
    if (!snapshot(db, VR_STORAGE_RETENTION_CTE " SELECT now()::text,days::text FROM parsed",
                  0, NULL, &policy, error) || !row_shape(policy, 1, 2)) goto done;
    char failed[32];
    snprintf(failed, sizeof(failed), "%" PRIu64, failed_seconds);
    const char *args[6] = {vr_db_result_value(policy, 0, 0, NULL), failed,
                           vr_db_result_value(policy, 0, 1, NULL)};
    if (!args[0] || !args[2]) goto done;
    const char *pages[] = {
        PAGE("w.updated_at", TERMINAL_DUE),
        PAGE("t.updated_at", PUBLISHED_DUE)
    };
    for (size_t page = 0; page < 2 && !(stop && *stop); ++page) {
        if (page && !strcmp(args[2], "0")) break;
        vr_db_transaction *tx = NULL;
        bool loaded = begin(db, &tx, error) && vr_scan_page(tx, &cursors[page], pages[page], 3, args, &rows, error);
        if (!tx || !vr_db_transaction_rollback_checked(tx) || !loaded) goto done;
        for (size_t i = 0; i < 50 && i < vr_db_result_rows(rows) && !(stop && *stop); ++i) {
            for (size_t j = 0; j < 3; ++j) {
                args[3+j] = vr_db_result_value(rows, i, j, NULL);
                if (!args[3+j]) goto done;
            }
            if (!reconcile(db, args, page != 0, stop, stats, error)) goto done;
        }
        if (!(stop && *stop) && !vr_scan_advance(&cursors[page], db, rows, 50, 3, 1, error)) goto done;
        vr_db_result_free(rows);
        rows = NULL;
    }
    ok = true;
done:
    vr_db_result_free(cursors[0].prior);
    vr_db_result_free(cursors[1].prior);
    vr_db_result_free(rows);
    vr_db_result_free(policy);
    if (!ok && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "storage retention transaction incomplete");
    return ok;
}
