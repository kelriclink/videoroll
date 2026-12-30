#include "recovery_ownership_native_cleanup.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CLAIM "c AS (SELECT $1::uuid t,$2::uuid w,$3::uuid j,$4::uuid token,$5::integer g)"
#define RECEIPT "(SELECT count(*)=1 AND bool_and(e.details->>'lease_token'=c.token::text)" \
 " FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id" \
 " AND e.kind='job.claimed' AND e.details->>'stage'='cleanup'" \
 " AND e.details->'attempts'=to_jsonb(j.attempts))"

static const char replay_sql[] = "WITH " CLAIM
 " SELECT EXISTS(SELECT 1 FROM c JOIN tasks t ON t.id=c.t"
 " JOIN vr2_workflows w ON w.id=c.w AND w.task_id=t.id"
 " JOIN vr2_jobs j ON j.id=c.j AND j.workflow_id=w.id AND j.task_id=t.id"
 " WHERE t.runtime_owner='rust' AND w.generation=c.g AND w.state='succeeded' AND w.current_stage='cleanup'"
 " AND j.generation=c.g AND j.stage='cleanup' AND j.state='succeeded' AND j.lease_token IS NULL"
 " AND j.lease_until IS NULL AND j.finished_at IS NOT NULL AND j.last_error IS NULL AND " RECEIPT
 " AND (SELECT count(*) FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
 " AND e.kind='storage.native_cleanup_fixture_scheduled' AND e.details=jsonb_build_object("
 " 'attempt',j.attempts,'generation',c.g,'result',j.result))=1"
 " AND (SELECT count(*) FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
 " AND e.kind='job.succeeded' AND e.details=jsonb_build_object('stage','cleanup','result',j.result))=1"
 " AND (SELECT count(*) FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
 " AND e.kind='workflow.succeeded' AND e.details='{}'::jsonb)=1)";

static const char guard_sql[] = "WITH " CLAIM
 " SELECT EXISTS(SELECT 1 FROM c JOIN tasks t ON t.id=c.t"
 " JOIN vr2_workflows w ON w.id=c.w AND w.task_id=t.id"
 " JOIN vr2_jobs j ON j.id=c.j AND j.workflow_id=w.id AND j.task_id=t.id"
 " WHERE t.runtime_owner='rust' AND t.status::text='published' AND w.generation=c.g"
 " AND w.state='running' AND w.current_stage='cleanup' AND j.generation=c.g AND j.stage='cleanup'"
 " AND j.state='running' AND j.lease_token=c.token AND j.lease_until>clock_timestamp() AND " RECEIPT
 " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
 " AND e.kind IN ('storage.native_cleanup_fixture_scheduled','job.succeeded','workflow.succeeded'))"
 " AND NOT EXISTS(SELECT 1 FROM pipeline_runs x WHERE x.task_id=t.id AND x.id<>w.id AND"
 " (x.generation>w.generation OR x.state NOT IN ('succeeded','failed','canceled')))"
 " AND NOT EXISTS(SELECT 1 FROM operation_inbox x WHERE x.task_id=t.id AND x.id<>j.id AND"
 " (x.p2_state IS NOT NULL OR x.stage='sau_publish' OR x.status NOT IN ('succeeded','failed','canceled','completed')))"
 " AND NOT COALESCE(w.configuration ? 'post_publish_p2',false)"
 " AND NOT EXISTS(SELECT 1 FROM publish_batches b WHERE b.task_id=t.id)"
 " AND NOT EXISTS(SELECT 1 FROM publish_jobs p WHERE p.task_id=t.id AND"
 " (p.batch_id IS NOT NULL OR p.state::text NOT IN ('published','failed') OR"
 " p.response_json->'receipt_verified'='false'::jsonb OR p.response_json->>'receipt_verified'='false'))"
 " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=t.id)"
 " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=t.id AND s.status::text NOT IN ('completed','failed','canceled'))"
 " AND NOT EXISTS(SELECT 1 FROM render_jobs r WHERE r.task_id=t.id AND r.status::text NOT IN ('completed','failed','canceled'))"
 " AND NOT EXISTS(SELECT 1 FROM render_executions r WHERE r.task_id=t.id AND"
 " (r.state NOT IN ('succeeded','failed','canceled') OR r.lease_until>clock_timestamp()))"
 " AND (SELECT count(*) FROM vr2_jobs p WHERE p.workflow_id=w.id AND p.stage='publish')=1"
 " AND EXISTS(SELECT 1 FROM vr2_jobs p WHERE p.workflow_id=w.id AND p.task_id=t.id AND p.generation=c.g"
 " AND p.stage='publish' AND p.state='succeeded' AND p.result->'confirmed'='true'::jsonb"
 " AND jsonb_typeof(CASE WHEN p.result ? 'bvid' THEN p.result->'bvid' ELSE p.result->'external_id' END)='string'"
 " AND octet_length(CASE WHEN p.result ? 'bvid' THEN p.result->>'bvid' ELSE p.result->>'external_id' END) BETWEEN 6 AND 200))";

/* A small fixture-only critical section. Block inserts as well as changed
 * rows: taking locks only on matching rows cannot fence new references. */
static const char fence_sql[] =
 "LOCK TABLE app_settings,assets,dubbing_jobs,operation_inbox,pipeline_runs,playout_asset_links,"
 " publish_batches,publish_jobs,render_executions,render_jobs,storage_object_refs,storage_objects,"
 " subtitle_jobs,subtitles,tasks,workflow_events IN SHARE ROW EXCLUSIVE MODE NOWAIT";

static const char ttl_sql[] =
 "SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'asset_ttl_days')='number'"
 " AND value_json->>'asset_ttl_days' ~ '^[0-9]{1,4}$' THEN CASE"
 " WHEN (value_json->>'asset_ttl_days')::int BETWEEN 1 AND 3650"
 " THEN (value_json->>'asset_ttl_days')::int*86400 ELSE 0 END ELSE 0 END"
 " FROM app_settings WHERE key='storage.retention'),0)::text";

static const char release_sql[] =
 "WITH eligible AS MATERIALIZED (SELECT o.storage_key FROM storage_objects o"
 " JOIN storage_object_refs r USING(storage_key) JOIN assets a USING(storage_key)"
 " WHERE a.task_id=$1::uuid AND a.kind::text='audio_wav' AND r.owner_type='workflow'"
 " AND r.owner_id=$2::uuid AND r.role='audio_wav' AND o.state='live' AND o.lease_until IS NULL"
 " AND o.manual_hold_until IS NULL AND a.sha256=o.checksum_sha256 AND a.sha256 ~ '^[0-9a-f]{64}$'"
 " AND a.size_bytes=o.size_bytes AND a.size_bytes>0"
 " AND o.storage_key ~ ('^work/'||$1::uuid::text||'/audio_'||left(a.sha256,16)||'_[0-9a-f]{12}[.]wav$')"
 " AND NOT EXISTS(SELECT 1 FROM assets other WHERE other.storage_key=o.storage_key AND other.id<>a.id)"
 " AND NOT EXISTS(SELECT 1 FROM storage_object_refs other WHERE other.storage_key=o.storage_key"
 " AND (other.owner_type,other.owner_id,other.role)<>(r.owner_type,r.owner_id,r.role))"
 " AND NOT EXISTS(SELECT 1 FROM subtitles s WHERE s.storage_key=o.storage_key)"
 " AND NOT EXISTS(SELECT 1 FROM playout_asset_links p WHERE p.asset_id=a.id OR p.source_asset_id=a.id)"
 " AND NOT EXISTS(SELECT 1 FROM render_executions x WHERE x.uploaded_asset_id=a.id)"
 " ORDER BY o.storage_key LIMIT 129),"
 " retained AS (UPDATE storage_objects o SET retain_until=GREATEST(o.retain_until,"
 " clock_timestamp()+($3::int*interval '1 second')),updated_at=now() FROM eligible e"
 " WHERE o.storage_key=e.storage_key AND (SELECT count(*) FROM eligible)<=128 RETURNING o.storage_key),"
 " released AS (DELETE FROM storage_object_refs r USING retained o WHERE r.storage_key=o.storage_key"
 " AND r.owner_type='workflow' AND r.owner_id=$2::uuid AND r.role='audio_wav' RETURNING r.storage_key)"
 " SELECT (SELECT count(*) FROM eligible)::text,(SELECT count(*) FROM retained)::text,"
 " (SELECT count(*) FROM released)::text";

static const char job_sql[] = "WITH " CLAIM
 " UPDATE vr2_jobs j SET state='succeeded',lease_token=NULL,lease_until=NULL,last_error=NULL,"
 " finished_at=now(),updated_at=now(),result=jsonb_build_object('retention','scheduled',"
 " 'released_references',$6::int,'grace_seconds',$7::int) FROM c WHERE j.id=c.j"
 " AND j.task_id=c.t AND j.workflow_id=c.w AND j.generation=c.g AND j.stage='cleanup'"
 " AND j.state='running' AND j.lease_token=c.token AND j.lease_until>clock_timestamp()";

static const char events_sql[] =
 "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
 " SELECT gen_random_uuid(),j.workflow_id,j.id,e.kind,e.details FROM vr2_jobs j"
 " CROSS JOIN LATERAL (VALUES ('job.succeeded',jsonb_build_object('stage','cleanup','result',j.result)),"
 " ('storage.native_cleanup_fixture_scheduled',jsonb_build_object('attempt',j.attempts,'generation',j.generation,'result',j.result)),"
 " ('workflow.succeeded','{}'::jsonb)) e(kind,details) WHERE j.id=$1::uuid";

static bool uuid(const char s[37]) {
    if (s[36]) return false;
    for (size_t i = 0; i < 36; ++i) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !s[i] || !strchr("0123456789abcdef", s[i])) return false;
    }
    return true;
}

static bool alive(const atomic_bool *cancelled) {
    return !cancelled || !atomic_load(cancelled);
}

static bool command(vr_db_transaction *tx, const char *sql, int n, const char *const p[],
                    unsigned long expect, vr_error *error) {
    vr_db_result *r = NULL;
    unsigned long affected = 0;
    bool ok = vr_db_transaction_query(tx, sql, n, p, &r, error) &&
              vr_db_result_affected_rows(r, &affected) && affected == expect;
    vr_db_result_free(r);
    return ok;
}

static bool rows(vr_db_transaction *tx, const char *sql, int n, const char *const p[],
                 size_t cols, vr_db_result **r, vr_error *error) {
    vr_db_result_free(*r);
    *r = NULL;
    return vr_db_transaction_query(tx, sql, n, p, r, error) &&
           vr_db_result_type(*r) == VR_DB_RESULT_ROWS &&
           vr_db_result_rows(*r) == 1 && vr_db_result_columns(*r) == cols;
}

static bool bit(const vr_db_result *r, bool *value) {
    const char *s = vr_db_result_value(r, 0, 0, NULL);
    if (!s || (strcmp(s, "t") && strcmp(s, "f"))) return false;
    *value = *s == 't';
    return true;
}

static bool count(const vr_db_result *r, size_t col, unsigned *out) {
    const char *s = vr_db_result_value(r, 0, col, NULL);
    if (!s || !*s || strlen(s) > 9) return false;
    unsigned n = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return false;
        n = n*10U + (unsigned)(*s - '0');
    }
    *out = n;
    return true;
}

bool vr_native_cleanup_fixture(vr_db_pool *db, const vr_cleanup_claim *c,
                               const atomic_bool *cancelled, vr_nc_outcome *out, vr_error *e) {
    if (out) *out = VR_NC_HELD;
    if (!db || !c || !out || !e || !uuid(c->task) || !uuid(c->workflow) ||
        !uuid(c->job) || !uuid(c->lease) || c->generation <= 0 || !alive(cancelled)) {
        vr_error_set(e, VR_ERROR_INVALID_ARGUMENT, "invalid cleanup fixture claim");
        return false;
    }
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    bool yes = false, ok = false;
    unsigned grace = 0, eligible = 0, retained = 0, released = 0;
    char gen[16], total[16], seconds[16];
    snprintf(gen, sizeof gen, "%" PRId32, c->generation);
    const char *p[] = {c->task,c->workflow,c->job,c->lease,gen,total,seconds};
    if (!vr_db_transaction_begin(db, &tx, e) ||
        !rows(tx, "SELECT current_database()='vr_cleanup_fixture' AND inet_server_addr() IS NULL",
              0, NULL, 1, &r, e) || !bit(r,&yes) || !yes ||
        !command(tx,"SET LOCAL statement_timeout='1s'",0,NULL,0,e) ||
        !command(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,0,e) ||
        !command(tx,fence_sql,0,NULL,0,e) || !alive(cancelled) ||
        !rows(tx,replay_sql,5,p,1,&r,e) || !bit(r,&yes)) goto done;
    if (yes && alive(cancelled)) {
        /* Read-only replay. No result acknowledged after failed rollback. */
        ok = vr_db_transaction_rollback_checked(tx);
        tx = NULL;
        if (ok) *out = VR_NC_REPLAYED;
        goto done;
    }
    if (!rows(tx,guard_sql,5,p,1,&r,e) || !bit(r,&yes) || !yes ||
        !rows(tx,ttl_sql,0,NULL,1,&r,e) || !count(r,0,&grace) || !grace ||
        !alive(cancelled)) goto done;
    snprintf(seconds, sizeof seconds, "%u", grace);
    if (!rows(tx,release_sql,3,(const char *const[]){c->task,c->workflow,seconds},3,&r,e) ||
        !count(r,0,&eligible) || !count(r,1,&retained) || !count(r,2,&released) ||
        eligible > 128 || eligible != retained || eligible != released || !alive(cancelled)) goto done;
    snprintf(total, sizeof total, "%u", released);
    if (!command(tx,job_sql,7,p,1,e) ||
        !command(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now()"
                    " WHERE id=$1::uuid AND state='running' AND current_stage='cleanup'",
                 1,&p[1],1,e) ||
        !command(tx,events_sql,1,&p[2],3,e) || !alive(cancelled) ||
        !rows(tx,replay_sql,5,p,1,&r,e) || !bit(r,&yes) || !yes) goto done;
    ok = vr_db_transaction_commit(tx,e);
    tx = NULL;
    *out = ok ? VR_NC_SCHEDULED : VR_NC_COMMIT_UNKNOWN;
done:
    vr_db_result_free(r);
    if (tx) vr_db_transaction_rollback(tx);
    if (!ok && e->code == VR_ERROR_NONE) vr_error_set(e,VR_ERROR_CONFLICT,"cleanup fixture proof held");
    return ok;
}
