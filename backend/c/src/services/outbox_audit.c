#include "videoroll/outbox_audit.h"
#include "outbox_publish_cleanup_policy.h"
#include "sau_publish_lifecycle_sql.h"
#include "yyjson.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static const char *const legacy_handlers[] = {
    "bilibili_publisher.process_job",
    "bilibili_publisher.auto_dub_p2",
    "social_publisher.process_job",
    "subtitle_service.push_publish_workflow_event",
    "subtitle_service.cleanup_task",
    "subtitle_service.push_render_workflow_event",
    "subtitle_service.push_dubbing_workflow_event",
    "subtitle_service.after_render_publish",
    "subtitle_service.cancel_workflow_run",
};
enum { LEGACY_HANDLER_COUNT = sizeof(legacy_handlers) / sizeof(legacy_handlers[0]) };
_Static_assert(LEGACY_HANDLER_COUNT == 9, "audit SQL expects nine legacy handlers");

/* Keep the Rust audit CASE order, aliases, and database sort order. In
 * particular, a queued SAU row need not be due or available to a worker,
 * and an acknowledged row says nothing about the outcome of publishing. */
static const char audit_prefix[] =
    "WITH legacy AS (SELECT ARRAY[$1,$2,$3,$4,$5,$6,$7,$8,$9]::text[] AS handlers) "
    "SELECT e.task_name,e.status,CASE "
    "WHEN e.status='native_completed' AND e.task_name IN "
    "('rust.publish.batch_finished','rust.publish.cleanup','rust.render.dubbing_failed','social_publisher.process_job') "
    "AND i.status='completed' AND i.runtime_engine=CASE "
    "WHEN e.task_name='social_publisher.process_job' THEN 'rust-sau-publish' "
    "WHEN e.task_name='rust.render.dubbing_failed' THEN 'rust-render-events' "
    "ELSE 'rust-publish-batch' END THEN 'native_acknowledged' "
    "WHEN e.status='native_pending' AND e.task_name IN ('rust.publish.batch_finished','rust.publish.cleanup') "
    "THEN ";
static const char batch_policy[] = VR_BATCH_DISPOSITION;
static const char audit_suffix[] =
    " "
    "WHEN e.status='native_pending' AND e.task_name='social_publisher.process_job' "
    "AND EXISTS(SELECT 1 FROM publish_jobs j JOIN tasks t ON t.id=j.task_id "
    "WHERE j.id::text=e.aggregate_id AND j.operation_key=e.operation_key AND t.runtime_owner='rust' "
    "AND " VR_SAU_PENDING_FENCE ") THEN 'native_sau_queue' "
    "WHEN e.status='native_running' AND e.task_name='social_publisher.process_job' "
    "AND i.runtime_engine='rust-sau-publish' AND i.status='processing' "
    "AND e.lease_owner LIKE 'rust-sau-publish:%' AND e.lease_owner=i.lease_owner "
    "AND e.lease_until IS NOT NULL AND i.lease_until IS NOT NULL AND i.lease_token IS NULL "
    "AND EXISTS(SELECT 1 FROM publish_jobs j JOIN tasks t ON t.id=j.task_id "
    "WHERE j.id::text=e.aggregate_id AND j.operation_key=e.operation_key AND t.runtime_owner='rust' "
    "AND j.state::text='submitting' AND j.lease_owner=e.lease_owner AND j.lease_until IS NOT NULL "
    "AND i.request_json->>'job_id'=j.id::text AND e.operation_key='publish-job:'||j.id::text "
    "AND e.event_type='publish.dispatch' AND e.aggregate_type='publish_job' "
    "AND e.args_json->'args'=jsonb_build_array(j.id::text) "
    "AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=e.operation_key AND dup.id<>e.id)) "
    "THEN 'native_sau_queue' "
    "WHEN e.status='dispatched' AND e.task_name=ANY(legacy.handlers) AND i.status='completed' "
    "AND i.runtime_engine='python' THEN 'legacy_acknowledged' "
    "WHEN e.status='pending' AND e.attempt_count=0 AND e.lease_owner IS NULL AND e.lease_until IS NULL "
    "AND e.delivered_at IS NULL AND i.id IS NULL AND e.task_name=ANY(legacy.handlers) THEN 'legacy_unattempted' "
    "ELSE 'requires_reconciliation' END AS disposition,count(*)::bigint AS count "
    "FROM outbox_events e LEFT JOIN operation_inbox i ON i.operation_key=e.operation_key CROSS JOIN legacy "
    "GROUP BY e.task_name,e.status,disposition ORDER BY e.task_name,e.status,disposition";

static const char note[] = "delivery ledger only; does not certify broker shutdown, historical workflow "
                           "migration, SAU availability, or platform receipts";

static bool encode_report(const vr_db_result *rows, char **json, bool *ready, vr_error *error) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *report = yyjson_mut_obj(doc);
    yyjson_mut_val *groups = yyjson_mut_arr(doc);
    yyjson_mut_val *catalog = yyjson_mut_arr(doc);
    int64_t blockers = 0;
    bool success = false;
    if (!report || !groups || !catalog) goto allocation_error;
    yyjson_mut_doc_set_root(doc, report);
    for (size_t k = 0U; k < LEGACY_HANDLER_COUNT; ++k) {
        if (!yyjson_mut_arr_add_str(doc, catalog, legacy_handlers[k])) goto allocation_error;
    }
    if (vr_db_result_type(rows) != VR_DB_RESULT_ROWS || vr_db_result_columns(rows) != 4U) goto invalid_row;
    for (size_t k = 0U; k < vr_db_result_rows(rows); ++k) {
        const char *handler = vr_db_result_value(rows, k, 0U, NULL);
        const char *status = vr_db_result_value(rows, k, 1U, NULL);
        const char *disposition = vr_db_result_value(rows, k, 2U, NULL);
        const char *raw_count = vr_db_result_value(rows, k, 3U, NULL);
        if (!handler || !status || !disposition || !raw_count) goto invalid_row;
        char *end = NULL;
        errno = 0;
        const intmax_t count = strtoimax(raw_count, &end, 10);
        if (errno != 0 || end == raw_count || *end || count <= 0 || count > INT64_MAX) goto invalid_row;
        const char *eligibility = !strcmp(disposition,"native_batch_queue") ? "CONSUMABLE" :
            (!strcmp(disposition,"native_batch_deferred") || !strcmp(disposition,"native_sau_queue")) ? "DEFERRED" :
            (!strcmp(disposition,"native_acknowledged") || !strcmp(disposition,"legacy_acknowledged")) ? "COMPLETED" :
            !strcmp(disposition,"requires_reconciliation") &&
            (strcmp(status,"native_pending") || !strcmp(handler,"rust.publish.cleanup") ||
             !strcmp(handler,"rust.publish.batch_finished") || !strcmp(handler,"social_publisher.process_job"))
                ? "RECONCILE_REQUIRED" : "UNSUPPORTED";
        if (!strcmp(eligibility,"UNSUPPORTED") || !strcmp(eligibility,"RECONCILE_REQUIRED")) {
            if (count > INT64_MAX - blockers) goto invalid_row;
            blockers += (int64_t)count;
        }
        yyjson_mut_val *group = yyjson_mut_obj(doc);
        if (!group || !yyjson_mut_obj_add_sint(doc, group, "count", (int64_t)count) ||
            !yyjson_mut_obj_add_str(doc, group, "eligibility", eligibility) ||
            !yyjson_mut_obj_add_strcpy(doc, group, "disposition", disposition) ||
            !yyjson_mut_obj_add_strcpy(doc, group, "handler", handler) ||
            !yyjson_mut_obj_add_strcpy(doc, group, "status", status) ||
            !yyjson_mut_arr_append(groups, group)) goto allocation_error;
    }
    if (!yyjson_mut_obj_add_bool(doc, report, "delivery_ledger_ready", blockers == 0) ||
        !yyjson_mut_obj_add_val(doc, report, "groups", groups) ||
        !yyjson_mut_obj_add_val(doc, report, "legacy_handler_catalog", catalog) ||
        !yyjson_mut_obj_add_str(doc, report, "note", note) ||
        !yyjson_mut_obj_add_sint(doc, report, "unresolved_delivery_rows", blockers)) goto allocation_error;
    *json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
    if (!*json) goto allocation_error;
    *ready = blockers == 0;
    success = true;
    goto done;

invalid_row:
    vr_error_set(error, VR_ERROR_INTERNAL, "invalid PostgreSQL outbox audit result");
    goto done;
allocation_error:
    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to encode outbox audit report");
done:
    yyjson_mut_doc_free(doc);
    return success;
}

bool vr_outbox_audit_snapshot(vr_db_transaction *tx, char **json, bool *ready, vr_error *error) {
    vr_db_result *rows = NULL;
    if (!tx || !json || !ready) return false;
    *json = NULL;
    *ready = false;
    char audit_sql[sizeof(audit_prefix)+sizeof(batch_policy)+sizeof(audit_suffix)-2];
    memcpy(audit_sql,audit_prefix,sizeof(audit_prefix)-1);
    memcpy(audit_sql+sizeof(audit_prefix)-1,batch_policy,sizeof(batch_policy)-1);
    memcpy(audit_sql+sizeof(audit_prefix)+sizeof(batch_policy)-2,audit_suffix,sizeof(audit_suffix));
    bool ok = vr_db_transaction_query(tx, audit_sql, LEGACY_HANDLER_COUNT, legacy_handlers, &rows, error) &&
              encode_report(rows, json, ready, error);
    vr_db_result_free(rows);
    return ok;
}

bool vr_outbox_audit(vr_db_pool *db, char **json, bool *ready, vr_error *error) {
    if (json) *json = NULL;
    if (ready) *ready = false;
    if (!db || !json || !ready) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid outbox audit arguments");
        return false;
    }

    vr_db_transaction *tx = NULL;
    vr_db_result *settings = NULL;
    if (!vr_db_transaction_begin_read_only(db, &tx, error)) return false;
    const bool configured = vr_db_transaction_query(tx,
        "SELECT set_config('row_security','off',true),set_config('statement_timeout','3s',true),set_config('lock_timeout','500ms',true)",
        0, NULL, &settings, error);
    vr_db_result_free(settings);
    const bool queried = configured && vr_outbox_audit_snapshot(tx, json, ready, error);
    if (!vr_db_transaction_rollback_checked(tx)) {
        free(*json);
        *json = NULL;
        *ready = false;
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to end read-only outbox audit transaction");
        return false;
    }
    return queried;
}
