#include "videoroll/alerts.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_ALERTS_MAX_JSON_BYTES (4U * 1024U * 1024U)
#define VR_ALERTS_DETAILS_MAX_BYTES (64U * 1024U)

#define ALERT_JSON_BASE_FIELDS \
    "'id',id::text,'fingerprint',fingerprint,'source',source,'severity',severity," \
    "'status',status,'title',title,'message',message,'details',details_json," \
    "'occurrence_count',occurrence_count"
#define ALERT_JSON_FIELDS ALERT_JSON_BASE_FIELDS \
    ",'first_seen_at',first_seen_at,'last_seen_at',last_seen_at," \
    "'acknowledged_at',acknowledged_at,'resolved_at',resolved_at"

/* GET only: the original decodes selected timestamps as Chrono Utc,
 * emitting AutoSi 0/3/6 fractional digits with Z. Guard dates outside the
 * qualified four-digit UTC years rather than misrepresent extended/BC
 * or nonfinite timestamps. Opaque details and mutation DTOs stay intact. */
#define ALERT_GET_MICROS(field) "to_char(" field " AT TIME ZONE 'UTC','US')"
#define ALERT_GET_TIMESTAMP(field) \
    "(to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN " ALERT_GET_MICROS(field) "='000000' THEN ''" \
    " WHEN right(" ALERT_GET_MICROS(field) ",3)='000' THEN '.'||left(" \
    ALERT_GET_MICROS(field) ",3) ELSE '.'||" ALERT_GET_MICROS(field) " END||'Z')"
#define ALERT_GET_UNQUALIFIED(field) \
    "(" field " IS NOT NULL AND (NOT isfinite(" field ") OR extract(year FROM " field \
    " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999))"
#define ALERT_GET_FIELDS ALERT_JSON_BASE_FIELDS \
    ",'first_seen_at'," ALERT_GET_TIMESTAMP("first_seen_at") \
    ",'last_seen_at'," ALERT_GET_TIMESTAMP("last_seen_at") \
    ",'acknowledged_at'," ALERT_GET_TIMESTAMP("acknowledged_at") \
    ",'resolved_at'," ALERT_GET_TIMESTAMP("resolved_at")

static bool copy_json_result(const vr_db_result *result, size_t row,
                             char **json, size_t *json_length,
                             bool null_as_json, vr_error *error) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (json == NULL || json_length == NULL || result == NULL ||
        row >= vr_db_result_rows(result) || vr_db_result_columns(result) == 0U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "alert query returned no JSON result");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (vr_db_result_is_null(result, row, 0U)) {
        if (!null_as_json) {
            vr_error_set(error, VR_ERROR_NOT_FOUND, "alert not found");
            return false;
        }
        copy = malloc(sizeof("null"));
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy alert response");
            return false;
        }
        memcpy(copy, "null", sizeof("null"));
        *json = copy;
        *json_length = sizeof("null") - 1U;
        return true;
    }
    raw = vr_db_result_value(result, row, 0U, &length);
    if (raw == NULL || length > VR_ALERTS_MAX_JSON_BYTES) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "alert response exceeds the configured byte limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy alert response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool query_json(vr_db_pool *database, const char *sql, int parameter_count,
                       const char *const parameters[], bool null_as_json,
                       char **json, size_t *json_length, vr_error *error) {
    vr_db_result *result = NULL;
    bool succeeded;
    if (!vr_db_query_params(database, sql, parameter_count, parameters,
                            &result, error)) {
        return false;
    }
    if (vr_db_result_rows(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "alert query returned an unexpected row count");
        return false;
    }
    succeeded = copy_json_result(result, 0U, json, json_length,
                                 null_as_json, error);
    vr_db_result_free(result);
    return succeeded;
}

static bool valid_uuid(const char *value) {
    size_t index;
    if (value == NULL || strlen(value) != 36U) return false;
    for (index = 0U; index < 36U; ++index) {
        const char byte = value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') return false;
        } else if (!((byte >= '0' && byte <= '9') ||
                     (byte >= 'a' && byte <= 'f') ||
                     (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool random_uuid_text(char output[37]) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t index;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) return false;
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (index = 0U; index < sizeof(bytes); ++index) {
        const size_t offset = index * 2U + (index >= 4U ? 1U : 0U) +
                              (index >= 6U ? 1U : 0U) + (index >= 8U ? 1U : 0U) +
                              (index >= 10U ? 1U : 0U);
        output[offset] = digits[bytes[index] >> 4U];
        output[offset + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[8] = '-';
    output[13] = '-';
    output[18] = '-';
    output[23] = '-';
    output[36] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool utf8_character_count(const char *value, size_t length,
                                 size_t *character_count) {
    size_t index;
    size_t count = 0U;
    if (value == NULL || character_count == NULL || memchr(value, '\0', length) != NULL) {
        return false;
    }
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)value[index];
        if ((byte & 0xc0U) != 0x80U) ++count;
    }
    *character_count = count;
    return true;
}

static bool report_string(const vr_json_document *document, const char *key,
                          const char *default_value, bool required,
                          const char **value, size_t *value_length,
                          vr_error *error) {
    if (!vr_json_object_has(document, key)) {
        if (required) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                         "alert report is missing a required string field");
            return false;
        }
        *value = default_value;
        *value_length = strlen(default_value);
        return true;
    }
    if (!vr_json_object_string(document, key, value, value_length) ||
        memchr(*value, '\0', *value_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "alert report contains a field with an invalid type");
        return false;
    }
    return true;
}

bool vr_alerts_list_json(vr_db_pool *database, const char *status,
                         const char *task_id, int64_t limit,
                         char **json, size_t *json_length, vr_error *error) {
    static const char query[] =
        "WITH selected AS MATERIALIZED (SELECT * FROM alert_events"
        " WHERE ($1::text='all' OR ($1::text='active' AND status IN ('open','acknowledged'))"
        " OR status=$1::text)"
        " AND ($2::uuid IS NULL OR details_json->>'task_id'=$2::uuid::text)"
        " ORDER BY last_seen_at DESC,id LIMIT $3::integer)"
        " SELECT CASE WHEN EXISTS(SELECT 1 FROM selected WHERE"
        " first_seen_at IS NULL OR last_seen_at IS NULL OR"
        ALERT_GET_UNQUALIFIED("first_seen_at") " OR " ALERT_GET_UNQUALIFIED("last_seen_at") " OR "
        ALERT_GET_UNQUALIFIED("acknowledged_at") " OR " ALERT_GET_UNQUALIFIED("resolved_at") ")"
        " THEN NULL ELSE (SELECT COALESCE(jsonb_agg(jsonb_build_object(" ALERT_GET_FIELDS ")"
        " ORDER BY last_seen_at DESC,id),'[]'::jsonb)::text FROM selected) END";
    char limit_text[32];
    const char *parameters[3];
    if (database == NULL || status == NULL || limit < 1 || limit > 1000 ||
        (task_id != NULL && !valid_uuid(task_id)) || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert list query");
        return false;
    }
    if (snprintf(limit_text, sizeof(limit_text), "%lld", (long long)limit) < 1) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format alert limit");
        return false;
    }
    parameters[0] = status;
    parameters[1] = task_id;
    parameters[2] = limit_text;
    if (!query_json(database, query, 3, parameters, false,
                    json, json_length, error)) {
        /* This list always returns an array (even if empty). SQL NULL is
         * the selected-date guard, not a missing resource. */
        if (error != NULL && error->code == VR_ERROR_NOT_FOUND)
            vr_error_set(error, VR_ERROR_INTERNAL, "alert timestamp exceeds qualified conversion bounds");
        return false;
    }
    return true;
}

bool vr_alerts_report_json(vr_db_pool *database, const char *request_body,
                           size_t request_body_length, char **json,
                           size_t *json_length, vr_error *error) {
    static const char *const allowed_keys[] = {
        "fingerprint", "source", "severity", "title", "message", "details", "resolved"
    };
    static const char upsert_query[] =
        "INSERT INTO alert_events(id,fingerprint,source,severity,title,message,details_json)"
        " VALUES($7::uuid,$1::text,$2::text,$3::text,$4::text,$5::text,$6::jsonb)"
        " ON CONFLICT(fingerprint) DO UPDATE SET"
        " source=EXCLUDED.source,severity=EXCLUDED.severity,title=EXCLUDED.title,"
        " message=EXCLUDED.message,details_json=EXCLUDED.details_json,"
        " occurrence_count=alert_events.occurrence_count+1,last_seen_at=now(),"
        " status=CASE WHEN alert_events.status='resolved' THEN 'open' ELSE alert_events.status END,"
        " resolved_at=CASE WHEN alert_events.status='resolved' THEN NULL ELSE alert_events.resolved_at END,"
        " acknowledged_at=CASE WHEN alert_events.status='resolved' THEN NULL ELSE alert_events.acknowledged_at END,"
        " updated_at=now() RETURNING jsonb_build_object(" ALERT_JSON_FIELDS ")::text";
    static const char resolve_query[] =
        "UPDATE alert_events SET status='resolved',resolved_at=now(),last_seen_at=now(),"
        " details_json=$2::jsonb,updated_at=now() WHERE fingerprint=$1::text"
        " RETURNING jsonb_build_object(" ALERT_JSON_FIELDS ")::text";
    vr_json_document *document = NULL;
    vr_json_value details_value;
    const char *fingerprint = NULL;
    const char *source = NULL;
    const char *severity = NULL;
    const char *title = NULL;
    const char *message = NULL;
    size_t fingerprint_length = 0U;
    size_t source_length = 0U;
    size_t severity_length = 0U;
    size_t title_length = 0U;
    size_t message_length = 0U;
    size_t fingerprint_chars = 0U;
    size_t source_chars = 0U;
    size_t title_chars = 0U;
    char *details_json = NULL;
    size_t details_length = 0U;
    bool resolved = false;
    char id[37];
    const char *parameters[7];
    vr_db_result *result = NULL;
    bool succeeded = false;

    if (database == NULL || request_body == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert report arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_json_parse(request_body, request_body_length, 2U * 1024U * 1024U,
                       &document, error)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION, "invalid alert report JSON body");
        return false;
    }
    if (!vr_json_root_is_object(document) ||
        !vr_json_object_has_only_keys(document, allowed_keys,
                                      sizeof(allowed_keys) / sizeof(allowed_keys[0]))) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "alert report must be an object with only supported fields");
        goto done;
    }
    if (!report_string(document, "fingerprint", "", true, &fingerprint,
                       &fingerprint_length, error) ||
        !report_string(document, "source", "", true, &source,
                       &source_length, error) ||
        !report_string(document, "severity", "warning", false, &severity,
                       &severity_length, error) ||
        !report_string(document, "title", "", true, &title,
                       &title_length, error) ||
        !report_string(document, "message", "", false, &message,
                       &message_length, error)) goto done;
    if (!utf8_character_count(fingerprint, fingerprint_length, &fingerprint_chars) ||
        !utf8_character_count(source, source_length, &source_chars) ||
        !utf8_character_count(title, title_length, &title_chars) ||
        fingerprint_chars == 0U || fingerprint_chars > 255U ||
        source_chars == 0U || source_chars > 64U ||
        title_chars == 0U || title_chars > 255U || message_length > 16000U ||
        !((severity_length == 4U && memcmp(severity, "info", 4U) == 0) ||
          (severity_length == 7U && memcmp(severity, "warning", 7U) == 0) ||
          (severity_length == 8U && memcmp(severity, "critical", 8U) == 0))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert report payload");
        goto done;
    }
    details_value = vr_json_object_get_value(document, vr_json_root_value(document), "details");
    if (!vr_json_object_has(document, "details")) {
        details_json = malloc(sizeof("{}"));
        if (details_json == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate alert details");
            goto done;
        }
        memcpy(details_json, "{}", sizeof("{}"));
        details_length = sizeof("{}") - 1U;
    } else if (!vr_json_value_is_object(document, details_value) ||
               !vr_json_value_write(document, details_value, VR_ALERTS_DETAILS_MAX_BYTES,
                                    &details_json, &details_length, error)) {
        if (error == NULL || error->code == VR_ERROR_NONE ||
            error->code == VR_ERROR_INVALID_ARGUMENT) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert report payload");
        }
        goto done;
    }
    if (vr_json_object_has(document, "resolved") &&
        !vr_json_object_bool(document, "resolved", &resolved)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "alert report resolved field must be a boolean");
        goto done;
    }
    if (resolved) {
        const char *resolve_parameters[2] = {fingerprint, details_json};
        if (!vr_db_query_params(database, resolve_query, 2, resolve_parameters,
                                &result, error)) goto done;
    } else {
        if (!random_uuid_text(id)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to generate alert identifier");
            goto done;
        }
        parameters[0] = fingerprint;
        parameters[1] = source;
        parameters[2] = severity;
        parameters[3] = title;
        parameters[4] = message;
        parameters[5] = details_json;
        parameters[6] = id;
        if (!vr_db_query_params(database, upsert_query, 7, parameters,
                                &result, error)) goto done;
    }
    if (vr_db_result_rows(result) == 0U) {
        char *null_json = malloc(sizeof("null"));
        if (null_json == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate null alert response");
            goto done;
        }
        memcpy(null_json, "null", sizeof("null"));
        *json = null_json;
        *json_length = sizeof("null") - 1U;
        succeeded = true;
    } else if (vr_db_result_rows(result) == 1U) {
        succeeded = copy_json_result(result, 0U, json, json_length, false, error);
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL, "alert upsert returned multiple rows");
    }
done:
    vr_db_result_free(result);
    free(details_json);
    vr_json_document_free(document);
    return succeeded;
}

bool vr_alerts_transition_json(vr_db_pool *database, const char *alert_id,
                               bool resolve, char **json, size_t *json_length,
                               vr_error *error) {
    static const char acknowledge_query[] =
        "UPDATE alert_events SET status='acknowledged',acknowledged_at=now(),updated_at=now()"
        " WHERE id=$1::uuid RETURNING jsonb_build_object(" ALERT_JSON_FIELDS ")::text";
    static const char resolve_query[] =
        "UPDATE alert_events SET status='resolved',resolved_at=now(),updated_at=now()"
        " WHERE id=$1::uuid RETURNING jsonb_build_object(" ALERT_JSON_FIELDS ")::text";
    const char *parameters[1] = {alert_id};
    vr_db_result *result = NULL;
    bool succeeded;
    if (database == NULL || !valid_uuid(alert_id) || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert identifier");
        return false;
    }
    if (!vr_db_query_params(database, resolve ? resolve_query : acknowledge_query,
                            1, parameters, &result, error)) return false;
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_NOT_FOUND, "alert not found");
        return false;
    }
    if (vr_db_result_rows(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "alert transition returned multiple rows");
        return false;
    }
    succeeded = copy_json_result(result, 0U, json, json_length, false, error);
    vr_db_result_free(result);
    return succeeded;
}

bool vr_alerts_scan_json(vr_db_pool *database, char **json, size_t *json_length,
                         vr_error *error) {
    static const char lock_query[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('vr2.alert.scan',0))";
    static const char scan_query[] =
        "WITH failed AS MATERIALIZED ("
        " SELECT j.id,j.task_id,j.stage,j.state,j.last_error,j.updated_at"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks m ON m.id=j.task_id AND m.runtime_owner='rust'"
        " WHERE j.state IN ('failed','unknown') AND w.generation=("
        "  SELECT MAX(x.generation) FROM vr2_workflows x WHERE x.task_id=j.task_id)"
        " ORDER BY j.updated_at DESC LIMIT 1000"
        "), upsert AS ("
        " INSERT INTO alert_events(id,fingerprint,source,severity,title,message,details_json)"
        " SELECT gen_random_uuid(),'vr2.job:'||f.id::text,'v2_job',"
        " CASE WHEN f.state='unknown' THEN 'critical' ELSE 'warning' END,"
        " 'V2 '||f.stage||' job '||f.state,COALESCE(f.last_error,''),"
        " jsonb_build_object('task_id',f.task_id,'job_id',f.id,'stage',f.stage,'state',f.state)"
        " FROM failed f ON CONFLICT(fingerprint) DO UPDATE SET"
        " severity=EXCLUDED.severity,title=EXCLUDED.title,message=EXCLUDED.message,"
        " details_json=EXCLUDED.details_json,last_seen_at=now(),updated_at=now()"
        " RETURNING fingerprint,jsonb_build_object(" ALERT_JSON_FIELDS ") AS item"
        "), selected AS ("
        " SELECT f.updated_at,u.item FROM failed f JOIN upsert u"
        " ON u.fingerprint='vr2.job:'||f.id::text"
        "), resolved_rows AS ("
        " UPDATE alert_events a SET status='resolved',resolved_at=now(),updated_at=now()"
        " WHERE a.source='v2_job' AND a.status!='resolved' AND NOT EXISTS ("
        "  SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        "  JOIN tasks m ON m.id=j.task_id AND m.runtime_owner='rust'"
        "  WHERE a.fingerprint=('vr2.job:'||j.id::text)"
        "    AND j.state IN ('failed','unknown') AND w.generation=("
        "     SELECT MAX(x.generation) FROM vr2_workflows x WHERE x.task_id=j.task_id)"
        " ) RETURNING 1"
        ")"
        " SELECT jsonb_build_object('scanned_at',clock_timestamp(),"
        " 'active',(SELECT count(*) FROM failed),"
        " 'opened_or_updated',(SELECT count(*) FROM failed),"
        " 'resolved',(SELECT count(*) FROM resolved_rows),"
        " 'alerts',COALESCE((SELECT jsonb_agg(item ORDER BY updated_at DESC) FROM selected),"
        " '[]'::jsonb))::text";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    bool succeeded = false;
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid alert scan arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    if (!vr_db_transaction_query(transaction, lock_query, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, scan_query, 0, NULL, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_json_result(result, 0U, json, json_length, false, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        free(*json);
        *json = NULL;
        *json_length = 0U;
        return false;
    }
    transaction = NULL;
    succeeded = true;
done:
    vr_db_result_free(result);
    vr_db_transaction_rollback(transaction);
    return succeeded;
}
