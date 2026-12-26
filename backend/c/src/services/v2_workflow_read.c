#include "videoroll/v2_workflow_read.h"
#include "workflow_native_read_sql.h"

#include <stdlib.h>
#include <string.h>

#define VR_WORKFLOW_RESPONSE_LIMIT (4U * 1024U * 1024U)
#define UTC_MICROS(field) "to_char(" field " AT TIME ZONE 'UTC','US')"
#define UTC_TIMESTAMP(field) \
    "(to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN " UTC_MICROS(field) "='000000' THEN ''" \
    " WHEN right(" UTC_MICROS(field) ",3)='000' THEN '.'||left(" \
    UTC_MICROS(field) ",3) ELSE '.'||" UTC_MICROS(field) " END||'Z')"
#define UTC_YEAR(field) "extract(year FROM " field " AT TIME ZONE 'UTC')"
#define TS_INVALID(field) "(NOT isfinite(" field ") OR " UTC_YEAR(field) ">262142)"
#define TS_HELD(field) "(" UTC_YEAR(field) " NOT BETWEEN 1 AND 9999)"
/* Rust WorkflowInfo is shared by Database::workflows (task list) and
 * Scheduler::workflow (detail). Select the exact nine fields from the
 * rust-v2-only compatibility view, not the physical pipeline_runs table.
 * generation is typed i32, not a business-state filter. SQL NULL required
 * fields are invalid; JSON null configuration is still a valid Value.
 * Original list is unbounded: 501 detects a whole-list hold, not truncation.
 * Both modes guard all selected typed dates and opaque configuration
 * before projection; no partial result, hidden fields or parent lookup. */
#define SELECT_FIELDS "SELECT id,task_id,generation,state,current_stage,configuration,last_error,created_at,updated_at FROM vr2_workflows"
#define QUALIFIED \
    " qualified AS MATERIALIZED (SELECT *,CASE" \
    " WHEN id IS NULL OR task_id IS NULL OR generation IS NULL OR state IS NULL OR current_stage IS NULL" \
    " OR configuration IS NULL OR created_at IS NULL OR updated_at IS NULL THEN 2" \
    " WHEN " TS_INVALID("created_at") " OR " TS_INVALID("updated_at") " THEN 2" \
    " WHEN " TS_HELD("created_at") " OR " TS_HELD("updated_at") \
    " OR octet_length(configuration::text)>262144 OR octet_length(current_stage)>65536" \
    " OR octet_length(state)>65536 OR COALESCE(octet_length(last_error),0)>65536 THEN 1" \
    " WHEN jsonb_path_exists(configuration,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') THEN 1" \
    " WHEN jsonb_path_exists(configuration,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 2" \
    " WHEN EXISTS(SELECT 1 FROM jsonb_path_query(configuration,'strict $.** ? (@.type() == \"number\")') AS n(v)" \
    " WHERE NOT (CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$'" \
    " THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric" \
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))" \
    " THEN 1 ELSE 0 END AS severity FROM selected WHERE (SELECT count(*) FROM selected)<=500)," \
    " projected AS MATERIALIZED (SELECT generation,severity,CASE WHEN severity=0 THEN" \
    " jsonb_build_object('id',id,'task_id',task_id,'generation',generation,'state',state," \
    " 'current_stage',current_stage,'configuration',configuration,'last_error',last_error," \
    " 'created_at'," UTC_TIMESTAMP("created_at") ",'updated_at'," UTC_TIMESTAMP("updated_at") ") END AS data FROM qualified)," \
    " bounds AS (SELECT COALESCE(max(severity),0) AS severity,(SELECT count(*) FROM selected) AS n," \
    " COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 AS bytes FROM projected)"
static const char list_query[] =
    "WITH selected AS MATERIALIZED (" SELECT_FIELDS
    " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 501),"
    QUALIFIED
    " SELECT severity::text,n::text,CASE WHEN severity=0 AND n<=500 AND bytes<=4194304 THEN"
    " (SELECT COALESCE(jsonb_agg(data ORDER BY generation DESC),'[]'::jsonb)::text FROM projected)"
    " END FROM bounds";
static const char detail_query[] =
    "WITH selected AS MATERIALIZED (" SELECT_FIELDS " WHERE id=$1::uuid),"
    QUALIFIED
    " SELECT severity::text,n::text,CASE WHEN severity=0 AND n=1 AND bytes<=4194304 THEN"
    " (SELECT data::text FROM projected) END FROM bounds";

/* Internal exact detail projection, shared with the dormant pause controller. */
const char *vr_workflow_detail_projection_sql(void) { return detail_query; }
const char *vr_workflow_list_projection_sql(void) { return list_query; }

static bool canonical_uuid(const char *id) {
    if (id == NULL || strlen(id) != 36U) return false;
    for (size_t i = 0U; i < 36U; ++i) {
        unsigned char c = (unsigned char)id[i];
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                     (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
static bool command(vr_db_transaction *tx, const char *sql, vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = vr_db_transaction_query(tx, sql, 0, NULL, &result, error);
    vr_db_result_free(result);
    return ok;
}
unsigned int vr_v2_workflow_read(vr_db_pool *database, const char *id,
                                 bool detail, char **response,
                                 size_t *response_length, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *result = NULL;
    const char *severity, *n, *raw;
    unsigned int status = 500U;
    size_t length = 0U;
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (database == NULL || response == NULL || response_length == NULL || !canonical_uuid(id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid workflow read");
        return 400U;
    }
    if (!vr_db_transaction_begin(database, &tx, error) ||
        !command(tx, "SET TRANSACTION READ ONLY", error) ||
        !command(tx, "SET LOCAL statement_timeout='3s'", error) ||
        !vr_db_transaction_query(tx, detail ? detail_query : list_query, 1,
                                 (const char *const[]){id}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 3U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow projection");
        goto done;
    }
    severity = vr_db_result_value(result, 0U, 0U, NULL);
    n = vr_db_result_value(result, 0U, 1U, NULL);
    if (severity == NULL || n == NULL ||
        (strcmp(severity, "0") != 0 && strcmp(severity, "1") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow data");
        goto done;
    }
    if (detail && strcmp(n, "0") == 0) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "workflow not found");
        status = 404U;
        goto done;
    }
    if (detail && strcmp(n, "1") != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow detail count");
        goto done;
    }
    raw = vr_db_result_value(result, 0U, 2U, &length);
    if (strcmp(severity, "1") == 0 || raw == NULL || length > VR_WORKFLOW_RESPONSE_LIMIT) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "workflow read exceeds qualified bounds");
        status = 503U;
        goto done;
    }
    *response = malloc(length + 1U);
    if (*response == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy workflow projection");
        goto done;
    }
    memcpy(*response, raw, length);
    (*response)[length] = '\0';
    *response_length = length;
    vr_error_clear(error);
    status = 200U;
done:
    vr_db_result_free(result);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    return status;
}
