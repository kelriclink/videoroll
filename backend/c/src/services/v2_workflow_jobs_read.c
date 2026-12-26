#include "videoroll/v2_workflow_jobs_read.h"
#include "workflow_native_read_sql.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_JOB_RESPONSE_LIMIT (4U * 1024U * 1024U)
#define UTC_MICROS(field) "to_char(" field " AT TIME ZONE 'UTC','US')"
#define UTC_TIMESTAMP(field) \
    "(to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN " UTC_MICROS(field) "='000000' THEN ''" \
    " WHEN right(" UTC_MICROS(field) ",3)='000' THEN '.'||left(" \
    UTC_MICROS(field) ",3) ELSE '.'||" UTC_MICROS(field) " END||'Z')"

/* Rust api::workflow_jobs -> Scheduler::jobs, no parent lookup/filter.
 * The original has no row limit. LIMIT 501 detects an unqualified >500
 * result; never return a truncated successful response. All 13 fields
 * are explicit, and no payload, lease token, task/generation or internal
 * bookkeeping enters the projection. Numeric JSONB qualification follows
 * the preceding workflow_events core: exact i64/u64 and short decimals.
 * Limit row/result, raw selected bytes and final escaped projection; these
 * do not claim to impose a hard PostgreSQL memory cap. */
#define DATE_INVALID(field) "(NOT isfinite(" field ") OR extract(year FROM " field " AT TIME ZONE 'UTC')>262142)"
#define DATE_HELD(field) "(extract(year FROM " field " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999)"
static const char query_prefix[] =
    "WITH selected AS MATERIALIZED (SELECT id,stage,state,attempts,max_attempts,"
    " operation_key,external_ticket,lease_until,available_at,last_error,result,created_at,updated_at"
    " FROM vr2_jobs WHERE workflow_id=$1::uuid ORDER BY created_at,id LIMIT 501),"
    " qualified AS MATERIALIZED (SELECT *,CASE"
    " WHEN count(*) OVER()>500 THEN 1"
    " WHEN id IS NULL OR stage IS NULL OR state IS NULL OR attempts IS NULL OR max_attempts IS NULL"
    " OR operation_key IS NULL OR available_at IS NULL OR created_at IS NULL OR updated_at IS NULL THEN 2"
    " WHEN " DATE_INVALID("available_at") " OR " DATE_INVALID("created_at") " OR " DATE_INVALID("updated_at")
    " OR (lease_until IS NOT NULL AND " DATE_INVALID("lease_until") ") THEN 2"
    " WHEN " DATE_HELD("available_at") " OR " DATE_HELD("created_at") " OR " DATE_HELD("updated_at")
    " OR (lease_until IS NOT NULL AND " DATE_HELD("lease_until") ")"
    " OR octet_length(result::text)>1048576 OR octet_length(stage)>65536 OR octet_length(state)>65536"
    " OR octet_length(operation_key)>65536 OR octet_length(external_ticket)>65536 OR octet_length(last_error)>65536 THEN 1"
    " WHEN jsonb_path_exists(result,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') THEN 1"
    " WHEN jsonb_path_exists(result,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 2"
    " WHEN EXISTS(SELECT 1 FROM jsonb_path_query(result,'strict $.** ? (@.type() == \"number\")') AS n(v)"
    " WHERE NOT (CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$'"
    " THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric"
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"
    " THEN 1 ELSE 0 END AS severity FROM selected),"
    " gate AS (SELECT COALESCE(max(severity),0) AS severity,COALESCE(sum(CASE WHEN severity=0 THEN "
    " octet_length(stage)::bigint+octet_length(state)+octet_length(operation_key)"
    " +COALESCE(octet_length(external_ticket),0)+COALESCE(octet_length(last_error),0)"
    " +COALESCE(octet_length(result::text),0) ELSE 0 END),0) AS bytes FROM qualified),";
static const char query_projection[] =
    " projected AS MATERIALIZED (SELECT id,created_at,"
    " CASE WHEN qualified.severity=0 AND gate.severity=0 AND gate.bytes<=4194304 THEN jsonb_build_object('id',id,'stage',stage,'state',state,'attempts',attempts,'max_attempts',max_attempts,"
    " 'operation_key',operation_key,'external_ticket',external_ticket,'lease_until'," UTC_TIMESTAMP("lease_until")
    ",'available_at'," UTC_TIMESTAMP("available_at") ",'last_error',last_error,'result',result,"
    " 'created_at'," UTC_TIMESTAMP("created_at") ",'updated_at'," UTC_TIMESTAMP("updated_at") ") END AS data"
    " FROM qualified CROSS JOIN gate WHERE gate.severity=0 AND gate.bytes<=4194304),"
    " bounds AS (SELECT COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 AS bytes FROM projected)"
    " SELECT severity::text,CASE WHEN severity=0 AND gate.bytes<=4194304 AND bounds.bytes<=4194304 THEN"
    " (SELECT COALESCE(jsonb_agg(data ORDER BY created_at,id),'[]'::jsonb)::text FROM projected)"
    " END FROM gate CROSS JOIN bounds";

bool vr_workflow_jobs_projection_sql(char *query,size_t cap) {
    if(!query||!cap)return false;
    int length=snprintf(query,cap,"%s%s",query_prefix,query_projection);
    return length>=0&&(size_t)length<cap;
}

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
unsigned int vr_v2_workflow_jobs_read(vr_db_pool *database,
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
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid workflow job read");
        return 400U;
    }
    char query[8192];
    if (!vr_workflow_jobs_projection_sql(query,sizeof(query))) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to format workflow jobs projection");
        return 500U;
    }
    if (!vr_db_transaction_begin(database, &tx, error) ||
        !command(tx, "SET TRANSACTION READ ONLY", error) ||
        !command(tx, "SET LOCAL statement_timeout='3s'", error) ||
        !vr_db_transaction_query(tx, query, 1, (const char *const[]){workflow_id}, &result, error))
        goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 2U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow job projection");
        goto done;
    }
    severity = vr_db_result_value(result, 0U, 0U, NULL);
    if (severity == NULL || (strcmp(severity, "0") != 0 && strcmp(severity, "1") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid workflow job data");
        goto done;
    }
    raw = vr_db_result_value(result, 0U, 1U, &length);
    if (strcmp(severity, "1") == 0 || raw == NULL || length > VR_JOB_RESPONSE_LIMIT) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "workflow jobs exceed qualified bounds");
        status = 503U;
        goto done;
    }
    *response = malloc(length + 1U);
    if (*response == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy workflow job projection");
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
