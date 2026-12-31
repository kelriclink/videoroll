#include "bili_subtitle_reconcile.h"
#include "../maintenance_cursor.h"

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stdio.h>
#include <string.h>

typedef enum { CONFIRMED, FAILED, UNCONFIRMED } outcome;
typedef struct {
    unsigned long unknown, retry, released, failed;
    size_t recovered, skipped;
    bool disabled;
} totals;

static bool query(vr_db_transaction *tx, vr_db_result **result, const char *sql,
                  int count, const char *const args[], vr_error *error) {
    vr_db_result_free(*result);
    *result = NULL;
    return vr_db_transaction_query(tx, sql, count, args, result, error);
}

static outcome finish(vr_db_transaction *tx, bool ok, vr_error *error) {
    if (!ok) return vr_db_transaction_rollback_checked(tx) ? FAILED : UNCONFIRMED;
    return vr_db_transaction_commit(tx, error) ? CONFIRMED : UNCONFIRMED;
}

/* tick compares the global JSON boolean; enqueue_locked additionally casts
 * the global and per-operation settings to SQL booleans. SHARE protects
 * settings even when the row does not exist at the start of a pass. */
static bool enabled(vr_db_transaction *tx, const char *id, bool *allowed, vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = query(tx, &result, id ?
        "SELECT 1 FROM app_settings WHERE (key='bilibili.publish' AND NOT (value_json->>'subtitle_sync_enabled')::boolean)"
        " OR (key='bilibili.subtitle_sync.'||$1 AND NOT (value_json->>'enabled')::boolean)" :
        "SELECT 1 FROM app_settings WHERE key='bilibili.publish' AND value_json->'subtitle_sync_enabled'='false'::jsonb",
        id ? 1 : 0, id ? &id : NULL, error);
    *allowed = ok && vr_db_result_rows(result) == 0;
    vr_db_result_free(result);
    return ok;
}

/* The sweep is one transaction. Neither a preparation timeout nor the
 * seven-day retention deadline is evidence that preSave failed. Never
 * clear inflight details, submitted tracks, attempts or publication data. */
static outcome expire(vr_db_pool *pool, totals *counts, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    totals staged = {0};
    bool ok = false, allowed;
    if (!vr_db_transaction_begin(pool, &tx, error)) return FAILED;
    if (!query(tx, &r, "LOCK TABLE app_settings IN SHARE MODE", 0, NULL, error) ||
        !enabled(tx, NULL, &allowed, error)) goto done;
    if (!allowed) { staged.disabled = true; ok = true; goto done; }
    if (!query(tx, &r,
            "UPDATE vr2_bilibili_subtitle_syncs SET state='unknown',lease_token=NULL,lease_until=NULL,"
            " last_error='subtitle draft preSave ownership expired; external status requires verification',updated_at=now()"
            " WHERE state='submitting' AND lease_until<now()", 0, NULL, error) ||
        !vr_db_result_affected_rows(r, &staged.unknown) ||
        !query(tx, &r,
            "UPDATE vr2_bilibili_subtitle_syncs SET state='failed',lease_token=NULL,lease_until=NULL,"
            " last_error='subtitle preparation expired; attempt budget exhausted',updated_at=now()"
            " WHERE attempts>=8 AND ((state='running' AND lease_until<now()) OR state='retry')", 0, NULL, error) ||
        !vr_db_result_affected_rows(r, &staged.failed) ||
        !query(tx, &r,
            "UPDATE vr2_bilibili_subtitle_syncs SET state='retry',lease_token=NULL,lease_until=NULL,"
            " next_attempt_at=now()+interval '60 seconds',last_error='subtitle preparation ownership expired',updated_at=now()"
            " WHERE state='running' AND attempts<8 AND lease_until<now()", 0, NULL, error) ||
        !vr_db_result_affected_rows(r, &staged.retry)) goto done;

    /* P2 reopening renews this deadline and re-pins the same keys. Lock
     * the parent before deleting, so an intervening renewal is rechecked. */
    if (!query(tx, &r,
            "WITH due AS MATERIALIZED (SELECT s.publish_job_id FROM vr2_bilibili_subtitle_syncs s"
            " WHERE (s.reference_deadline<now() OR s.state='failed') AND EXISTS (SELECT 1 FROM storage_object_refs r"
            " WHERE r.owner_id=s.publish_job_id AND r.owner_type='bilibili_subtitle' AND r.role='native_srt')"
            " ORDER BY s.publish_job_id FOR UPDATE OF s)"
            " DELETE FROM storage_object_refs r USING due WHERE r.owner_id=due.publish_job_id"
            " AND r.owner_type='bilibili_subtitle' AND r.role='native_srt'", 0, NULL, error) ||
        !vr_db_result_affected_rows(r, &staged.released)) goto done;
    ok = query(tx, &r,
        "SELECT 1 FROM vr2_bilibili_subtitle_syncs s WHERE (s.state IN ('running','submitting') AND s.lease_until<now())"
        " OR ((s.reference_deadline<now() OR s.state='failed') AND EXISTS (SELECT 1 FROM storage_object_refs r"
        " WHERE r.owner_id=s.publish_job_id AND r.owner_type='bilibili_subtitle' AND r.role='native_srt')) LIMIT 1",
        0, NULL, error) && !vr_db_result_rows(r) && enabled(tx, NULL, &allowed, error) && allowed;
done:
    vr_db_result_free(r);
    outcome status = finish(tx, ok, error);
    if (status == CONFIRMED) *counts = staged;
    return status;
}

/* Only the literal v2/sub/<task>/<job>/subtitle.srt writer layout is
 * DB-only here. No normalization or legacy fallback: verify_original_read
 * would have to open, hash, register and retain an original-layout asset.
 * Check BOTH the latest asset examined by recover_confirmed and the one
 * selected by the most recent successful subtitle receipt. */
static bool source(vr_db_transaction *tx, vr_db_result **r, const char *task, const char *workflow,
                   vr_error *error) {
    return query(tx, r,
        "WITH latest AS MATERIALIZED (SELECT storage_key FROM assets WHERE task_id=$1::uuid"
        " AND kind::text='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE),"
        " sub AS MATERIALIZED (SELECT result FROM vr2_jobs WHERE task_id=$1::uuid AND workflow_id=$2::uuid"
        " AND stage='subtitle' AND state='succeeded' ORDER BY finished_at DESC,id DESC LIMIT 1 FOR UPDATE),"
        " layout AS (SELECT '^v2/sub/'||$1::uuid::text||'/[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}/subtitle[.]srt$' AS pattern)"
        " SELECT a.storage_key FROM latest l CROSS JOIN layout LEFT JOIN sub ON true"
        " JOIN assets a ON a.storage_key=COALESCE(sub.result->>'srt_key',l.storage_key)"
        " JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
        " WHERE a.task_id=$1::uuid AND a.kind::text='subtitle_srt' AND l.storage_key ~ pattern AND a.storage_key ~ pattern"
        " AND (sub.result->'no_speech' IS NULL OR sub.result->'no_speech'='false'::jsonb)"
        " AND (sub.result->'srt_key' IS NULL OR jsonb_typeof(sub.result->'srt_key')='string')"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a,o",
        2, (const char *[]){task, workflow}, error);
}

/* Publish job, sync and P2 are all the same operation. Keep a digest of
 * the entire expected row (including receipt) across writes and triggers. */
static outcome recover(vr_db_pool *pool, const vr_db_result *jobs, size_t row, totals *counts, vr_error *error) {
    const char *id = vr_db_result_value(jobs, row, 0, NULL);
    const char *task = vr_db_result_value(jobs, row, 1, NULL);
    const char *workflow = vr_db_result_value(jobs, row, 2, NULL);
    const char *prior = vr_db_result_value(jobs, row, 3, NULL);
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL, *asset = NULL, *timeline = NULL, *proof = NULL;
    bool ok = false, allowed, changed = false;
    if (!vr_db_transaction_begin(pool, &tx, error)) return FAILED;
    if (!query(tx, &r, "SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",
               1, &task, error)) goto done;
    if (!vr_db_result_rows(r)) goto skip;
    if (!query(tx, &r, "LOCK TABLE app_settings IN SHARE MODE", 0, NULL, error) ||
        !enabled(tx, id, &allowed, error)) goto done;
    if (!allowed) goto skip;
    if (!source(tx, &asset, task, workflow, error)) goto done;
    if (!vr_db_result_rows(asset)) goto skip;
    const char *key = vr_db_result_value(asset, 0, 0, NULL);
    if (!query(tx, &timeline,
            "SELECT o.storage_key FROM storage_objects o JOIN assets a USING(storage_key)"
            " WHERE o.storage_key=left($1::text,-length('subtitle.srt'))||'segments.json' AND o.state='live'"
            " AND a.task_id=$2::uuid AND a.kind::text='segments_json' LIMIT 1 FOR UPDATE OF o,a",
            2, (const char *[]){key, task}, error)) goto done;
    const char *linked = vr_db_result_value(timeline, 0, 0, NULL);

    /* A changed receipt, state or any leftover sync evidence is not a
     * fresh confirmation. Do not adopt it or overwrite it. */
    if (!query(tx, &proof,
            "SELECT encode(sha256(convert_to((to_jsonb(i)||jsonb_build_object("
            " 'bili_sync_source_key',$5::text,'bili_sync_aid',(result_json->>'aid')::bigint,"
            " 'bili_sync_bvid',result_json->>'bvid','bili_sync_parts',(result_json->>'parts')::smallint,"
            " 'bili_sync_state','pending','bili_sync_created_at',now(),'bili_sync_next_attempt_at',now()+interval '120 seconds',"
            " 'bili_sync_reference_deadline',now()+interval '7 days','updated_at',now()))::text,'UTF8')),'hex')"
            " FROM operation_inbox i WHERE id=$1::uuid AND task_id=$2::uuid AND workflow_id=$3::uuid"
            " AND runtime_engine='rust-v2' AND stage='publish' AND status='succeeded'"
            " AND encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex')=$4"
            " AND result_json->'native_bilibili'='true'::jsonb AND result_json->'confirmed'='true'::jsonb"
            " AND jsonb_typeof(result_json->'aid') IN ('number','string')"
            " AND CASE WHEN result_json->>'aid' ~ '^[+]?[0-9]+$' AND pg_input_is_valid(result_json->>'aid','bigint')"
            " THEN (result_json->>'aid')::bigint>0 ELSE false END"
            " AND jsonb_typeof(result_json->'bvid')='string' AND result_json->>'bvid' ~ '^BV[A-Za-z0-9]{1,30}$'"
            " AND jsonb_typeof(result_json->'parts')='number' AND result_json->>'parts' IN ('1','2')"
            " AND bili_sync_state IS NULL AND bili_sync_created_at IS NULL AND bili_sync_attempts=0"
            " AND bili_sync_source_key IS NULL AND bili_sync_source_checksum IS NULL AND bili_sync_submitted='{}'::jsonb"
            " AND bili_sync_aid IS NULL AND bili_sync_bvid IS NULL AND bili_sync_parts IS NULL AND bili_sync_last_error IS NULL"
            " AND bili_sync_lease_token IS NULL AND bili_sync_lease_until IS NULL AND bili_sync_inflight_cid IS NULL"
            " AND bili_sync_inflight_lan IS NULL AND bili_sync_inflight_checksum IS NULL FOR UPDATE",
            5, (const char *[]){id, task, workflow, prior, key}, error)) goto done;
    if (!vr_db_result_rows(proof)) goto skip;
    unsigned long n;
    if (!query(tx, &r,
            "UPDATE operation_inbox SET bili_sync_source_key=$2,bili_sync_aid=(result_json->>'aid')::bigint,"
            " bili_sync_bvid=result_json->>'bvid',bili_sync_parts=(result_json->>'parts')::smallint,"
            " bili_sync_state='pending',bili_sync_created_at=now(),bili_sync_next_attempt_at=now()+interval '120 seconds',"
            " bili_sync_reference_deadline=now()+interval '7 days',updated_at=now() WHERE id=$1::uuid AND bili_sync_state IS NULL",
            2, (const char *[]){id, key}, error) || !vr_db_result_affected_rows(r, &n) || n != 1 ||
        !query(tx, &r,
            "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
            " SELECT k,'bilibili_subtitle',$1::uuid,'native_srt' FROM unnest(ARRAY[$2::text,$3::text]) k"
            " WHERE k IS NOT NULL ON CONFLICT DO NOTHING", 3, (const char *[]){id, key, linked}, error)) goto done;
    if (!query(tx, &r,
            "SELECT 1 FROM operation_inbox i JOIN storage_object_refs r ON r.owner_id=i.id"
            " JOIN storage_objects o USING(storage_key) WHERE i.id=$1::uuid"
            " AND encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex')=$2"
            " AND r.storage_key IN ($3,$4) AND o.state='live' AND r.owner_type='bilibili_subtitle'"
            " AND r.role='native_srt' FOR SHARE OF r",
            4, (const char *[]){id, vr_db_result_value(proof, 0, 0, NULL), key, linked}, error) ||
        vr_db_result_rows(r) != (linked ? 2U : 1U) || !source(tx, &r, task, workflow, error) ||
        !vr_db_result_rows(r) || strcmp(vr_db_result_value(r, 0, 0, NULL), key) ||
        !enabled(tx, id, &allowed, error) || !allowed) goto done;
    changed = true;
skip:
    ok = true;
done:
    vr_db_result_free(proof);
    vr_db_result_free(timeline);
    vr_db_result_free(asset);
    vr_db_result_free(r);
    outcome status = finish(tx, ok, error);
    if (status == CONFIRMED) {
        if (changed) ++counts->recovered;
        else ++counts->skipped;
    }
    return status;
}

static outcome discover(vr_db_pool *pool, totals *counts, const volatile sig_atomic_t *stop, vr_error *error) {
    vr_db_result *jobs = NULL;
    vr_db_transaction *tx = NULL;
    /* Keep the result but release the sole connection before per-job writes. */
    if (!vr_db_transaction_begin_read_only(pool, &tx, error)) return FAILED;
    vr_scan_cursor cursor = {.key="maintenance.scan.bili_subtitle"};
    const char *args[2];
    bool ok = vr_scan_page(tx, &cursor,
            "SELECT i.id,i.task_id,i.workflow_id,encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex'),"
            " COALESCE(i.finished_at,'infinity') AS stamp"
            " FROM operation_inbox i WHERE runtime_engine='rust-v2' AND stage='publish' AND status='succeeded'"
            " AND result_json->>'native_bilibili'='true' AND bili_sync_state IS NULL"
            " AND EXISTS (SELECT 1 FROM assets a WHERE a.task_id=i.task_id AND a.kind::text='subtitle_srt')"
            " AND ($1::timestamptz IS NULL OR COALESCE(i.finished_at,'infinity')<$1"
            " OR (COALESCE(i.finished_at,'infinity')=$1 AND i.id>$2::uuid))"
            " ORDER BY stamp DESC,i.id LIMIT 31", 0, args, &jobs, error);
    outcome status = finish(tx, ok, error);
    for (size_t i = 0; status == CONFIRMED && i < 30 && i < vr_db_result_rows(jobs); ++i) {
        if (stop && *stop) break;
        status = recover(pool, jobs, i, counts, error);
    }
    if (status == CONFIRMED && !(stop && *stop) && !vr_scan_advance(&cursor, pool, jobs, 30, 4, 0, error))
        status = UNCONFIRMED;
    vr_db_result_free(cursor.prior);
    vr_db_result_free(jobs);
    return status;
}

int vr_bili_subtitle_reconcile_tick(const volatile sig_atomic_t *stop) {
    vr_config config;
    vr_error error = {0};
    vr_db_pool *pool = NULL;
    vr_db_result *r = NULL;
    totals counts = {0};
    if (!vr_config_load(&config, &error)) {
        fprintf(stderr, "Subtitle reconciliation configuration invalid\n");
        return 2;
    }
    if (!config.native_bilibili_allowed || !config.native_bilibili_subtitles) {
        fprintf(stderr, "Subtitle reconciliation requires VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true"
                        " and VIDEOROLL_V2_BILIBILI_SUBTITLES not false or 0\n");
        return 2;
    }
    if (!vr_db_pool_open(config.database_url, 1, 10, &pool, &error) ||
        !vr_db_query_params(pool, "SELECT set_config('statement_timeout','10s',false),"
                                  "set_config('row_security','off',false),"
                                  "set_config('default_transaction_isolation','read committed',false)",
                            0, NULL, &r, &error)) {
        fprintf(stderr, "Subtitle reconciliation database setup failed\n");
        vr_db_pool_close(pool);
        return 1;
    }
    vr_db_result_free(r);
    outcome status = stop && *stop ? CONFIRMED : expire(pool, &counts, &error);
    if (status == CONFIRMED && !counts.disabled && !(stop && *stop))
        status = discover(pool, &counts, stop, &error);
    vr_db_pool_close(pool);
    if (status != CONFIRMED) {
        fprintf(stderr, "Subtitle reconciliation %s; inspect durable state before restart"
                " (confirmed unknown=%lu retry=%lu released=%lu recovered=%zu failed=%lu)\n",
                status == UNCONFIRMED ? "unconfirmed" : "failed",
                counts.unknown, counts.retry, counts.released, counts.recovered, counts.failed);
        return 1;
    }
    if (!stop || counts.unknown || counts.retry || counts.failed || counts.released || counts.recovered || counts.skipped) {
        if (counts.disabled) puts("Subtitle reconciliation: disabled");
        else printf("Subtitle reconciliation: unknown=%lu retry=%lu released=%lu recovered=%zu skipped=%zu failed=%lu\n",
                    counts.unknown, counts.retry, counts.released, counts.recovered, counts.skipped, counts.failed);
        fflush(stdout);
    }
    return 0;
}
