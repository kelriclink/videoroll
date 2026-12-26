#include "videoroll/workflow_event_read.h"
#include "workflow_native_read_sql.h"

#include <stdlib.h>
#include <string.h>

#define VR_EVENT_RESPONSE_LIMIT (4U * 1024U * 1024U)
#define UTC_MICROS(field) "to_char(" field " AT TIME ZONE 'UTC','US')"
#define UTC_TIMESTAMP(field) \
    "(to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN " UTC_MICROS(field) "='000000' THEN ''" \
    " WHEN right(" UTC_MICROS(field) ",3)='000' THEN '.'||left(" \
    UTC_MICROS(field) ",3) ELSE '.'||" UTC_MICROS(field) " END||'Z')"

/* Rust api::workflow_events -> Database::job_events -> EventRow. No parent
 * lookup or stage filter: select only the first 500 canonical audit rows.
 * Rust SQL leaves ties in created_at unspecified; so does this core.
 * Required fields, typed Chrono dates and opaque serde Value are qualified
 * before projection. Never return partial rows or refill a held page.
 * JSONB preserves the durable integer or decimal spelling; qualify only
 * i64/u64 integers and short decimals with exact integer significand and
 * denominator <=10^15 before serde's f64 division. Deep/large/other
 * payloads are conservatively held, not converted to a different value. */
static const char query[] =
    "WITH selected AS MATERIALIZED (SELECT id,job_id,kind,details,created_at"
    " FROM workflow_events WHERE workflow_id=$1::uuid ORDER BY created_at ASC LIMIT 500),"
    " qualified AS MATERIALIZED (SELECT *,CASE"
    " WHEN id IS NULL OR kind IS NULL OR details IS NULL OR created_at IS NULL THEN 2"
    " WHEN NOT isfinite(created_at) OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 THEN 2"
    " WHEN extract(year FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999"
    " OR octet_length(details::text)>262144 OR octet_length(kind)>65536 THEN 1"
    " WHEN jsonb_path_exists(details,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') THEN 1"
    " WHEN jsonb_path_exists(details,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 2"
    " WHEN EXISTS(SELECT 1 FROM jsonb_path_query(details,'strict $.** ? (@.type() == \"number\")') AS n(v)"
    " WHERE NOT (CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$'"
    " THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric"
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"
    " THEN 1 ELSE 0 END AS severity FROM selected),"
    " projected AS MATERIALIZED (SELECT created_at,severity,CASE WHEN severity=0 THEN"
    " jsonb_build_object('id',id,'job_id',job_id,'kind',kind,'details',details,'created_at',"
    UTC_TIMESTAMP("created_at") ") END AS data FROM qualified),"
    " bounds AS (SELECT COALESCE(max(severity),0) AS severity,"
    " COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 AS bytes FROM projected)"
    " SELECT severity::text,CASE WHEN severity=0 AND bytes<=4194304 THEN"
    " (SELECT COALESCE(jsonb_agg(data ORDER BY created_at ASC),'[]'::jsonb)::text FROM projected)"
    " END FROM bounds";

const char *vr_workflow_event_projection_sql(void) { return query; }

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
unsigned int vr_workflow_events_read(vr_db_pool *database,
                                     const char *workflow_id,
                                     char **response, size_t *response_length,
                                     vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *result = NULL;
    unsigned int status = 500U;
    size_t length = 0U;
    const char *severity, *raw;
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (database == NULL || response == NULL || response_length == NULL ||
        !canonical_uuid(workflow_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid workflow event read");
        return 400U;
    }
    if (!vr_db_transaction_begin(database, &tx, error) ||
        !command(tx, "SET TRANSACTION READ ONLY", error) ||
        !command(tx, "SET LOCAL statement_timeout='3s'", error) ||
        !vr_db_transaction_query(tx, query, 1, (const char *const[]){workflow_id}, &result, error))
        goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 2U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow event projection");
        goto done;
    }
    severity = vr_db_result_value(result, 0U, 0U, NULL);
    if (severity == NULL || (strcmp(severity, "0") != 0 && strcmp(severity, "1") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow event data");
        goto done;
    }
    raw = vr_db_result_value(result, 0U, 1U, &length);
    if (strcmp(severity, "1") == 0 || raw == NULL || length > VR_EVENT_RESPONSE_LIMIT) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "workflow events exceed qualified bounds");
        status = 503U;
        goto done;
    }
    *response = malloc(length + 1U);
    if (*response == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy workflow event projection");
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
