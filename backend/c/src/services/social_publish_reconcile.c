#include "videoroll/social_publish_reconcile.h"

#include <stdio.h>

static const char stale_sql[] =
    "UPDATE vr2_social_publish_intents SET state='unknown',updated_at=now(),"
    " last_error='SAU handoff may have reached the browser worker; verify before retry'"
    " WHERE state='dispatching' AND dispatched_at<now()-interval '2 minutes'";

/* Rust filters trim().is_empty(), but stores the original nonblank string. */
#define SPACES "U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000'"
#define NONBLANK(field) "CASE WHEN btrim(" field "," SPACES ")<>'' THEN " field " END"

/* Use effective transitions for paging: whitespace and the JSON string
 * "false" must not pin the first 100 positions. Never infer a link from
 * the task or newest job alone. Reuse the predicate under both row locks. */
#define RECEIPT_SOURCE \
    " FROM vr2_social_publish_intents i JOIN publish_jobs j" \
    " ON j.id=i.sau_job_id AND j.task_id=i.task_id AND j.platform::text=i.platform" \
    " AND j.account_id=i.account_id" \
    " CROSS JOIN LATERAL (SELECT " NONBLANK("j.external_id") " AS eid," \
    " " NONBLANK("j.external_url") " AS url) proof" \
    " CROSS JOIN LATERAL (SELECT CASE" \
    " WHEN j.state::text IN ('submitted','published') AND (eid IS NOT NULL OR url IS NOT NULL)" \
    " THEN j.state::text WHEN j.state::text='failed' THEN 'failed'" \
    " WHEN j.state::text='unknown' OR (j.state::text='submitted' AND j.response_json->>'runtime'='rust'" \
    " AND j.response_json->'receipt_verified'='false'::jsonb) THEN 'unknown' END AS target) receipt" \
    " WHERE i.state IN ('accepted','unknown') AND i.state<>target"

static const char scan_sql[] =
    "SELECT i.id,i.task_id,i.platform,i.account_id,i.sau_job_id,i.attempt,i.state"
    RECEIPT_SOURCE
    " ORDER BY i.updated_at,i.id LIMIT 100";

/* The scan conveys identity only. PostgreSQL rechecks changed tuples at
 * lock acquisition; SKIP LOCKED defers busy pairs. SHARE blocks a job
 * update (including non-key evidence) without writing the receipt ledger.
 * Hold rows beyond the Rust Value/Chrono decode subset rather than using
 * unreadable evidence. Keep private payloads entirely inside PostgreSQL. */
static const char reconcile_sql[] =
    "WITH locked AS MATERIALIZED (SELECT i.id,target,eid,url"
    RECEIPT_SOURCE
    " AND i.id=$1::uuid AND i.task_id=$2::uuid AND i.platform=$3 AND i.account_id=$4::uuid"
    " AND i.sau_job_id=$5::uuid AND i.attempt=$6::integer AND i.state=$7"
    " AND i.video_key IS NOT NULL AND i.fingerprint IS NOT NULL"
    " AND i.metadata IS NOT NULL AND i.platform_options IS NOT NULL"
    " AND i.created_at IS NOT NULL AND i.updated_at IS NOT NULL"
    " AND NOT EXISTS (SELECT FROM (VALUES (i.dispatched_at),(i.accepted_at),(i.finished_at),"
    " (i.created_at),(i.updated_at)) ts(stamp) WHERE NOT isfinite(stamp)"
    " OR extract(year FROM stamp AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999)"
    " AND NOT EXISTS (SELECT FROM (VALUES (i.metadata),(i.platform_options),(j.response_json)) v(node)"
    " WHERE CASE WHEN octet_length(node::text)>262144 THEN true ELSE"
    " jsonb_path_exists(node,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
    " OR jsonb_path_exists(node,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') END)"
    " FOR UPDATE OF i SKIP LOCKED FOR SHARE OF j SKIP LOCKED),"
    " changed AS (UPDATE vr2_social_publish_intents i SET state=l.target,external_id=l.eid,"
    " external_url=l.url,finished_at=now(),updated_at=now(),"
    " last_error=CASE WHEN l.target='unknown' THEN COALESCE(i.last_error,"
    " 'SAU platform receipt not independently verified; check platform before retry') ELSE NULL END"
    " FROM locked l WHERE i.id=l.id AND i.state=$7 AND i.state<>l.target RETURNING i.id,i.state),"
    " released AS (DELETE FROM storage_object_refs r USING changed c"
    " WHERE c.state IN ('published','submitted','failed') AND r.owner_type='v2_sau_publish'"
    " AND r.owner_id=c.id) SELECT id FROM changed";

static bool reconcile_receipts(vr_db_pool *pool, const volatile sig_atomic_t *stopping,
                               size_t *changed, vr_error *error) {
    vr_db_transaction *scan = NULL;
    vr_db_result *page = NULL;
    if (!vr_db_transaction_begin_read_only(pool, &scan, error)) return false;
    if (!vr_db_transaction_query(scan, scan_sql, 0, NULL, &page, error)) {
        vr_db_transaction_rollback(scan);
        return false;
    }
    /* Keep the detached scan result, not a connection or a long transaction.
     * One autocommitted statement per pair, including its exact release_refs. */
    bool ok = vr_db_transaction_commit(scan, error);
    for (size_t row = 0; ok && row < vr_db_result_rows(page); ++row) {
        if (stopping && *stopping) break;
        const char *keys[7];
        for (size_t i = 0; i < 7; ++i) keys[i] = vr_db_result_value(page, row, i, NULL);
        vr_db_result *result = NULL;
        ok = vr_db_query_params(pool, reconcile_sql, 7, keys, &result, error);
        if (ok) *changed += vr_db_result_rows(result);
        vr_db_result_free(result);
    }
    vr_db_result_free(page);
    return ok;
}

int vr_social_reconcile_tick(vr_db_pool *pool, const volatile sig_atomic_t *stopping) {
    vr_error error = {0};
    vr_db_result *result = NULL;
    unsigned long stale = 0;
    size_t receipts = 0;
    if (stopping && *stopping) return 0;
    bool ok = vr_db_query_params(pool, stale_sql, 0, NULL, &result, &error) &&
              vr_db_result_affected_rows(result, &stale);
    vr_db_result_free(result);
    if (!ok) (void)fprintf(stderr, "social dispatch recovery failed: %s\n", error.message);
    if ((!stopping || !*stopping) && !reconcile_receipts(pool, stopping, &receipts, &error)) {
        (void)fprintf(stderr, "social receipt reconciliation failed: %s\n", error.message);
        ok = false;
    }
    if (!stopping || stale || receipts) {
        (void)printf("social reconciliation: stale=%lu receipts=%zu\n", stale, receipts);
        (void)fflush(stdout);
    }
    return ok ? 0 : 1;
}
