#include "outbox_adopt.h"
#include "videoroll/config.h"
#include "videoroll/outbox_audit.h"
#include "videoroll/outbox_publish_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Offline only. Set isolation before taking any snapshot: even if the
 * server default is repeatable read, eligibility must see all writes
 * committed before acquisition of the six exclusion locks. */
static const char locks[] =
    "LOCK TABLE tasks,pipeline_runs,publish_batches,publish_jobs,operation_inbox,outbox_events"
    " IN SHARE ROW EXCLUSIVE MODE NOWAIT";

#define UNTOUCHED \
    " AND t.runtime_owner='rust' AND NOT EXISTS(SELECT 1 FROM pipeline_runs w" \
    " WHERE w.task_id=t.id AND w.engine<>'rust-v2' AND w.state NOT IN" \
    " ('succeeded','failed','canceled','completed','superseded'))" \
    " AND e.status='pending' AND e.attempt_count=0 AND e.lease_owner IS NULL" \
    " AND e.lease_until IS NULL AND e.delivered_at IS NULL" \
    " AND isfinite(e.available_at) AND isfinite(e.created_at) AND e.created_at<=now()" \
    " AND e.heartbeat_at IS NULL AND e.last_error IS NULL" \
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb" \
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox i WHERE i.operation_key=e.operation_key)" \
    " AND NOT EXISTS(SELECT 1 FROM outbox_events o WHERE o.operation_key=e.operation_key AND o.id<>e.id)"

static const char batches[] =
    "WITH eligible AS MATERIALIZED (SELECT e.id,e.operation_key,e.args_json,"
    " CASE WHEN e.task_name='subtitle_service.cleanup_task' THEN 'rust.publish.cleanup'"
    " ELSE 'rust.publish.batch_finished' END AS handler"
    " FROM outbox_events e JOIN publish_batches b ON e.aggregate_id=b.id::text"
    " JOIN tasks t ON t.id=b.task_id WHERE e.aggregate_type='publish_batch'" UNTOUCHED
    " AND ((e.task_name='subtitle_service.cleanup_task' AND e.event_type='publish.cleanup'"
    " AND e.operation_key='publish-cleanup:'||b.id::text AND b.state='succeeded' AND b.cleanup_enqueued_at IS NULL"
    " AND e.args_json->'args'=jsonb_build_array(t.id::text,b.id::text))"
    " OR (e.task_name='subtitle_service.push_publish_workflow_event' AND e.event_type='workflow.publish.finished'"
    " AND b.state IN ('succeeded','failed','partial_failed')"
    " AND e.operation_key='workflow-publish-finished:'||b.id::text||':'||b.state"
    " AND e.args_json->'args'=jsonb_build_array(b.id::text,b.state,t.id::text)))),"
    " moved AS (UPDATE outbox_events e SET status='native_pending',task_name=a.handler,updated_at=now()"
    " FROM eligible a WHERE e.id=a.id RETURNING e.id=a.id AND e.status='native_pending'"
    " AND e.task_name=a.handler AND e.operation_key=a.operation_key AND e.args_json=a.args_json AS valid)"
    " SELECT (SELECT count(*) FROM eligible),count(*) FILTER (WHERE valid) FROM moved";

/* Rust enqueue finds the already-adopted event and only adds its inbox.
 * Never INSERT a replacement event. Also defer nonempty bvid/aid: even
 * though Rust adopt omits these, its own pending fence rejects them. */
static const char social[] =
    "WITH eligible AS MATERIALIZED (SELECT e.id,e.operation_key,e.args_json,j.id AS job"
    " FROM outbox_events e JOIN publish_jobs j ON j.id::text=e.aggregate_id AND j.operation_key=e.operation_key"
    " JOIN tasks t ON t.id=j.task_id WHERE e.task_name='social_publisher.process_job'"
    " AND e.event_type='publish.dispatch' AND e.aggregate_type='publish_job'" UNTOUCHED
    " AND t.source_license::text<>'unknown' AND t.status::text<>'canceled'"
    " AND j.platform::text IN ('douyin','kuaishou','xiaohongshu') AND j.state::text='submitting'"
    " AND j.started_at IS NULL AND j.finished_at IS NULL AND j.lease_owner IS NULL AND j.lease_until IS NULL"
    " AND j.heartbeat_at IS NULL"
    " AND NOT j.upload_active AND j.upload_progress=0 AND j.external_id IS NULL AND j.external_url IS NULL"
    " AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')=''"
    " AND j.response_json IS NULL AND NOT (j.meta_json ? 'retry_of_job_id')"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs prior WHERE prior.id<>j.id AND prior.task_id=j.task_id"
    " AND prior.platform=j.platform AND prior.account_id IS NOT DISTINCT FROM j.account_id"
    " AND prior.state::text IN ('submitting','submitted','published','unknown'))"
    " AND j.account_id IS NOT NULL AND j.operation_key='publish-job:'||j.id::text"
    " AND e.args_json->'args'=jsonb_build_array(j.id::text)),"
    " moved AS (UPDATE outbox_events e SET status='native_pending',updated_at=now()"
    " FROM eligible a WHERE e.id=a.id RETURNING a.operation_key,a.job,"
    " e.id=a.id AND e.status='native_pending' AND e.operation_key=a.operation_key"
    " AND e.task_name='social_publisher.process_job' AND e.args_json=a.args_json AS valid),"
    " queued AS (INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json)"
    " SELECT gen_random_uuid(),operation_key,'rust-sau-publish','pending',jsonb_build_object('job_id',job)"
    " FROM moved WHERE valid RETURNING operation_key,runtime_engine,status,request_json)"
    " SELECT (SELECT count(*) FROM eligible),count(*) FROM queued q JOIN eligible a USING(operation_key)"
    " WHERE q.runtime_engine='rust-sau-publish' AND q.status='pending'"
    " AND q.request_json=jsonb_build_object('job_id',a.job)";

static bool execute(vr_db_transaction *tx, const char *sql, char *count, vr_error *error) {
    vr_db_result *r = NULL;
    if (!vr_db_transaction_query(tx, sql, 0, NULL, &r, error)) return false;
    bool ok = true;
    if (count) {
        const char *expected = vr_db_result_value(r, 0, 0, NULL);
        const char *actual = vr_db_result_value(r, 0, 1, NULL);
        ok = vr_db_result_rows(r) == 1 && expected && actual && !strcmp(expected, actual) &&
             *actual && strlen(actual) < 21 && strspn(actual, "0123456789") == strlen(actual);
        if (ok) strcpy(count, actual);
        else vr_error_set(error, VR_ERROR_CONFLICT, "incomplete event or inbox transition");
    }
    vr_db_result_free(r);
    return ok;
}

/* The read-only report is already encoded with two-space indentation. */
static bool report(const char *batch, const char *sau, char *audit) {
    if (printf("{\n  \"adopted_batch_events\": %s,\n  \"adopted_sau_events\": %s,\n  \"audit\": ",
               batch, sau) < 0) return false;
    char *line = audit, *end;
    while ((end = strchr(line, '\n')) != NULL) {
        *end = 0;
        if (puts(line) == EOF || fputs("  ", stdout) == EOF) return false;
        line = end + 1;
    }
    return puts(line) != EOF && puts("}") != EOF && fflush(stdout) == 0;
}

static int adopt(vr_db_pool *db, bool sau_ready) {
    vr_db_transaction *tx = NULL;
    vr_error error = {0};
    char batch[21] = "0", sau[21] = "0";
    if (!vr_db_transaction_begin(db, &tx, &error)) {
        fprintf(stderr, "outbox adoption: %s\n", error.message);
        return 1;
    }
    if (!execute(tx, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED", NULL, &error) ||
        !execute(tx, "SET LOCAL row_security=off", NULL, &error) ||
        !execute(tx, "SET LOCAL statement_timeout='15s'", NULL, &error) ||
        !execute(tx, "SET LOCAL lock_timeout='500ms'", NULL, &error) ||
        !execute(tx, locks, NULL, &error) || !execute(tx, batches, batch, &error) ||
        (sau_ready && !execute(tx, social, sau, &error))) {
        bool closed = vr_db_transaction_rollback_checked(tx);
        fprintf(stderr, "outbox adoption %s: %s\n",
                closed ? "rolled back" : "rollback unconfirmed; inspect ledger", error.message);
        return 1;
    }
    bool unknown=false;
    if (!vr_db_transaction_commit_checked(tx, &unknown, &error)) {
        fprintf(stderr, "outbox adoption COMMIT %s; inspect durable ledger before proceeding\n",
                unknown ? "unconfirmed; quarantine" : "rejected");
        return 1;
    }
    char *audit = NULL;
    bool ready = false;
    bool ok = vr_outbox_audit(db, &audit, &ready, &error) && report(batch, sau, audit);
    free(audit);
    if (!ok) {
        fprintf(stderr, "outbox adoption committed (batch=%s sau=%s); report failed; run outbox-audit\n",
                batch, sau);
        return 1;
    }
    return 0;
}

int vr_outbox_adopt(int argc, char **argv) {
    bool quiesced = false, sau_ready = false;
    const char *usage = "Usage: %s outbox-adopt --quiesced [--sau-ready]\n";
    for (int n = 2; n < argc; ++n) {
        if (!strcmp(argv[n], "--quiesced") && !quiesced) quiesced = true;
        else if (!strcmp(argv[n], "--sau-ready") && !sau_ready) sau_ready = true;
        else if (argc == 3 && (!strcmp(argv[n], "--help") || !strcmp(argv[n], "-h"))) {
            printf(usage, argv[0]);
            return 0;
        } else {
            fprintf(stderr, usage, argv[0]);
            return 2;
        }
    }
    const char *gate = getenv("VIDEOROLL_V2_C_OUTBOX_ADOPT");
    if (!gate || strcmp(gate, "true") || !quiesced || !vr_outbox_publish_native_only()) {
        fprintf(stderr, "Error: adoption requires VIDEOROLL_V2_C_OUTBOX_ADOPT=true, native-only mode and explicit stopped-producers/consumers confirmation\n");
        return 1;
    }
    vr_config cfg;
    vr_error error = {0};
    if (!vr_config_load(&cfg, &error) || !*cfg.database_url) {
        fprintf(stderr, "outbox adoption requires valid backend configuration\n");
        return 1;
    }
    const char *standalone = getenv("VIDEOROLL_V2_STANDALONE");
    const char *broker = getenv("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX");
    bool invalid_social = cfg.social_publish_allowed && (!cfg.social_publisher_url ||
                          strcmp(cfg.social_publisher_url, "http://127.0.0.1:18087"));
    if (cfg.legacy_publish_allowed || cfg.compat_writes_allowed || cfg.legacy_orchestrator_url ||
        cfg.compat_orchestrator_url || (broker && !strcmp(broker, "true")) ||
        (standalone && !strcmp(standalone, "true") && (cfg.worker_gateway || invalid_social))) {
        fprintf(stderr, "outbox adoption conflicts with legacy or standalone configuration\n");
        return 1;
    }
    vr_db_pool *db = NULL;
    if (!vr_db_pool_open(cfg.database_url, 1, 10, &db, &error)) {
        fprintf(stderr, "outbox adoption: %s\n", error.message);
        return 1;
    }
    int status = adopt(db, sau_ready);
    vr_db_pool_close(db);
    return status;
}
