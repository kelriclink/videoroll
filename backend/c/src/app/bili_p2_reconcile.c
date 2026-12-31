#include "bili_p2_reconcile.h"
#include "../maintenance_cursor.h"

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stdio.h>

typedef enum { CONFIRMED, DEFERRED, UNCONFIRMED } outcome;

/* No reconnect or retry. A failed COMMIT is not proof of a rollback. */
static outcome finish(vr_db_transaction *tx, bool ok, vr_error *error) {
    if (!ok) return vr_db_transaction_rollback_checked(tx) ? DEFERRED : UNCONFIRMED;
    return vr_db_transaction_commit(tx, error) ? CONFIRMED : UNCONFIRMED;
}

static bool query(vr_db_transaction *tx, vr_db_result **result, const char *sql,
                  int n, const char *const args[], vr_error *error) {
    vr_db_result_free(*result);
    *result = NULL;
    return vr_db_transaction_query(tx, sql, n, args, result, error);
}

static bool pin(vr_db_transaction *tx, const char *key, const char *id, vr_error *error) {
    const char *args[] = {key, id};
    vr_db_result *result = NULL;
    bool ok = query(tx, &result,
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'bilibili_subtitle',$2::uuid,'native_srt') ON CONFLICT DO NOTHING",
        2, args, error);
    vr_db_result_free(result);
    return ok;
}

static bool verify_reopen(vr_db_transaction *tx, const char *id, const char *expected,
                          const char *source, const char *timeline, vr_error *error) {
    vr_db_result *result = NULL;
    const char *args[] = {id, expected, source, timeline};
    bool ok = query(tx, &result,
        "SELECT 1 FROM operation_inbox i JOIN storage_object_refs r ON r.owner_id=i.id"
        " JOIN storage_objects o ON o.storage_key=r.storage_key"
        " WHERE i.id=$1::uuid AND encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex')=$2"
        " AND r.storage_key IN ($3,$4) AND o.state='live' AND r.owner_type='bilibili_subtitle'"
        " AND r.role='native_srt' FOR SHARE OF r",
        4, args, error) && vr_db_result_rows(result) == (timeline ? 2U : 1U);
    vr_db_result_free(result);
    return ok;
}

/* Lock the live object first (GC fence). Then revalidate the exact P2,
 * subtitle and dubbing identities under row locks. Both P2 and subtitle
 * views project the SAME original publish operation, not new jobs. */
static outcome reopen(vr_db_pool *pool, const char *id, const char *task, const char *dub,
                      size_t *reopened, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *source = NULL, *proof = NULL, *result = NULL;
    const char *timeline = NULL;
    const char *args[] = {id, task, dub, NULL};
    bool ok = false, changed = false;
    unsigned long rows;
    if (!vr_db_transaction_begin(pool, &tx, error)) return DEFERRED;
    if (!query(tx, &source,
            "SELECT o.storage_key FROM storage_objects o"
            " JOIN vr2_bilibili_subtitle_syncs s ON s.source_key=o.storage_key"
            " JOIN vr2_dubbing_runs d ON d.source_srt_key=s.source_key"
            " WHERE s.publish_job_id=$1::uuid AND s.task_id=$2::uuid"
            " AND d.job_id=$3::uuid AND d.task_id=$2::uuid AND o.state='live' FOR UPDATE OF o",
            3, args, error)) goto done;
    if (!vr_db_result_rows(source)) goto skip;
    args[3] = vr_db_result_value(source, 0, 0, NULL);
    /* Compare the entire expected operation after all writes, without
     * returning the original receipt or submitted track data to the CLI. */
    if (!query(tx, &proof,
            "SELECT encode(sha256(convert_to((to_jsonb(i)||jsonb_build_object("
            " 'bili_sync_parts',2,'bili_sync_attempts',0,'bili_sync_next_attempt_at',now(),"
            " 'bili_sync_state',CASE WHEN i.bili_sync_state='submitted' THEN 'pending' ELSE i.bili_sync_state END,"
            " 'bili_sync_lease_token',NULL,'bili_sync_lease_until',NULL,"
            " 'bili_sync_reference_deadline',now()+interval '7 days','updated_at',now()))::text,'UTF8')),'hex')"
            " FROM operation_inbox i JOIN vr2_dubbing_runs d ON d.job_id=i.p2_dubbing_job_id"
            " AND d.task_id=i.task_id AND d.source_srt_key=i.bili_sync_source_key"
            " WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND i.p2_dubbing_job_id=$3::uuid"
            " AND i.runtime_engine='rust-v2' AND i.stage='publish' AND i.p2_state='published'"
            " AND i.bili_sync_source_key=$4 AND i.bili_sync_parts=1"
            " AND i.bili_sync_state IN ('submitted','pending','retry') FOR UPDATE OF i,d",
            4, args, error)) goto done;
    if (!vr_db_result_rows(proof)) goto skip;
    if (!query(tx, &result,
            "UPDATE vr2_bilibili_subtitle_syncs SET expected_parts=2,"
            " state=CASE WHEN state='submitted' THEN 'pending' ELSE state END,"
            " attempts=0,next_attempt_at=now(),lease_token=NULL,lease_until=NULL,"
            " reference_deadline=now()+interval '7 days',updated_at=now()"
            " WHERE publish_job_id=$1::uuid AND task_id=$2::uuid AND source_key=$3"
            " AND expected_parts=1 AND state IN ('submitted','pending','retry')",
            3, (const char *[]){id, task, args[3]}, error) ||
        !vr_db_result_affected_rows(result, &rows) || rows != 1 ||
        !pin(tx, args[3], id, error)) goto done;

    /* retain_timeline: only the exact sibling of .../subtitle.srt, if live
     * and registered as this task's segments_json. No file access. */
    if (!query(tx, &result,
            "SELECT o.storage_key FROM storage_objects o JOIN assets a USING(storage_key)"
            " WHERE right($1::text,length('/subtitle.srt'))='/subtitle.srt'"
            " AND o.storage_key=left($1,-length('/subtitle.srt'))||'/segments.json'"
            " AND a.task_id=$2::uuid AND a.kind::text='segments_json' AND o.state='live'"
            " FOR UPDATE OF o,a LIMIT 1", 2, (const char *[]){args[3], task}, error)) goto done;
    timeline = vr_db_result_value(result, 0, 0, NULL);
    if (timeline && !pin(tx, timeline, id, error)) goto done;
    if (!verify_reopen(tx, id, vr_db_result_value(proof, 0, 0, NULL), args[3], timeline, error)) goto done;
    changed = true;
skip:
    ok = true;
done:
    vr_db_result_free(result);
    vr_db_result_free(proof);
    vr_db_result_free(source);
    outcome status = finish(tx, ok, error);
    if (status == CONFIRMED && changed) ++*reopened;
    return status;
}

static outcome subtitles(vr_db_pool *pool, size_t *reopened, const volatile sig_atomic_t *stop,
                         vr_error *error) {
    vr_db_result *records = NULL;
    vr_db_transaction *tx = NULL;
    if (!vr_db_transaction_begin_read_only(pool, &tx, error)) return DEFERRED;
    vr_scan_cursor cursor = {.key="maintenance.scan.bili_p2"};
    const char *args[2];
    bool ok = vr_scan_page(tx, &cursor,
        "SELECT a.publish_job_id,a.task_id,a.dubbing_job_id,COALESCE(a.finished_at,'infinity') AS stamp"
        " FROM vr2_bilibili_p2_appends a"
        " JOIN vr2_bilibili_subtitle_syncs s ON s.publish_job_id=a.publish_job_id"
        " WHERE a.state='published' AND s.expected_parts=1 AND s.state IN ('submitted','pending','retry')"
        " AND ($1::timestamptz IS NULL OR (COALESCE(a.finished_at,'infinity'),a.publish_job_id)>($1,$2::uuid))"
        " ORDER BY stamp,a.publish_job_id LIMIT 31", 0, args, &records, error);
    /* A transaction result owns its data, not a pool lease. */
    outcome status = finish(tx, ok, error);
    for (size_t i = 0; status == CONFIRMED && i < 30 && i < vr_db_result_rows(records); ++i) {
        if (stop && *stop) break;
        const char *id = vr_db_result_value(records, i, 0, NULL);
        status = reopen(pool, id, vr_db_result_value(records, i, 1, NULL),
                        vr_db_result_value(records, i, 2, NULL), reopened, error);
        if (status != CONFIRMED) fprintf(stderr, "P2 subtitle reconciliation incomplete: %s\n", id);
    }
    if (status == CONFIRMED && !(stop && *stop) && !vr_scan_advance(&cursor, pool, records, 30, 3, 0, error))
        status = UNCONFIRMED;
    vr_db_result_free(cursor.prior);
    vr_db_result_free(records);
    return status;
}

static outcome expire(vr_db_pool *pool, unsigned long *count, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *result = NULL;
    unsigned long changed = 0;
    if (!vr_db_transaction_begin(pool, &tx, error)) return DEFERRED;
    /* One conditional UPDATE: PostgreSQL rechecks state and claim time
     * after a competing worker finishes or renews the claim. */
    bool ok = query(tx, &result,
        "UPDATE vr2_bilibili_p2_appends SET state='unknown',"
        " last_error='P2 worker stopped during external side effect; manual verification required',"
        " updated_at=now() WHERE state IN ('uploading','submitting')"
        " AND claimed_at<now()-interval '30 minutes'", 0, NULL, error) &&
        vr_db_result_affected_rows(result, &changed);
    vr_db_result_free(result);
    outcome status = finish(tx, ok, error);
    if (status == CONFIRMED) *count = changed;
    return status;
}

int vr_bili_p2_reconcile_tick(const volatile sig_atomic_t *stop) {
    vr_config config;
    vr_error error = {0};
    vr_db_pool *pool = NULL;
    vr_db_result *result = NULL;
    if (!vr_config_load(&config, &error)) {
        fprintf(stderr, "P2 reconciliation setup: %s\n", error.message);
        return 2;
    }
    if (!config.native_bilibili_allowed) {
        fprintf(stderr, "P2 reconciliation requires VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true\n");
        return 2;
    }
    if (!vr_db_pool_open(config.database_url, 1, 10, &pool, &error) ||
        !vr_db_query_params(pool, "SET statement_timeout='10s'", 0, NULL, &result, &error)) {
        fprintf(stderr, "P2 reconciliation setup: %s\n", error.message);
        vr_db_pool_close(pool);
        return 1;
    }
    vr_db_result_free(result);
    size_t reopened = 0;
    unsigned long stale = 0;
    outcome sync = stop && *stop ? CONFIRMED : subtitles(pool, &reopened, stop, &error);
    if (sync == DEFERRED) fprintf(stderr, "P2 subtitle extension deferred\n");
    outcome sweep = sync == UNCONFIRMED ? UNCONFIRMED :
                    stop && *stop ? CONFIRMED : expire(pool, &stale, &error);
    vr_db_pool_close(pool);
    if (sweep != CONFIRMED) {
        fprintf(stderr, "P2 %s %s; inspect durable state before proceeding (confirmed reopened=%zu)\n",
                sync == UNCONFIRMED ? "subtitle extension" : "stale sweep",
                sweep == UNCONFIRMED ? "unconfirmed" : "failed", reopened);
        return 1;
    }
    if (!stop || stale || reopened) {
        (void)printf("P2 reconciliation: stale=%lu reopened=%zu\n", stale, reopened);
        (void)fflush(stdout);
    }
    return sync == CONFIRMED ? 0 : 1;
}
