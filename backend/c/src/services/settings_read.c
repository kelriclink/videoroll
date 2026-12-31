#include "videoroll/settings_read.h"
#include "storage_retention_sql.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool vr_settings_storage_json(vr_db_pool *database, bool include_capabilities,
                              bool cleanup_enabled, bool scheduled_cleanup_enabled,
                              uint64_t failed_retention_hours,
                              char **json, size_t *json_length, vr_error *error) {
    static const char query[] =
        VR_STORAGE_RETENTION_CTE
        " SELECT jsonb_strip_nulls(jsonb_build_object('asset_ttl_days',days,'capabilities',"
        " CASE WHEN $1::boolean THEN jsonb_build_object("
        " 'native_published_retention_enabled',days>0,"
        " 'terminal_cleanup_enabled',$2::boolean,"
        " 'legacy_scheduled_cleanup_configured',$2::boolean AND $3::boolean,"
        " 'failed_retention_hours',$4::bigint,"
        " 'manual_cleanup_batch_limit',32) ELSE NULL END))::text FROM parsed";
    char hours[32];
    const char *parameters[4];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *raw;
    size_t length = 0U;
    char *copy;
    int written;

    if (database == NULL || json == NULL || json_length == NULL ||
        failed_retention_hours > 3650U * 24U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage settings query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    written = snprintf(hours, sizeof(hours), "%llu",
                       (unsigned long long)failed_retention_hours);
    if (written < 0 || (size_t)written >= sizeof(hours)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "storage retention serialization failed");
        return false;
    }
    parameters[0] = include_capabilities ? "true" : "false";
    parameters[1] = cleanup_enabled ? "true" : "false";
    parameters[2] = scheduled_cleanup_enabled ? "true" : "false";
    parameters[3] = hours;
    if (!vr_db_transaction_begin_read_only(database, &transaction, error)) {
        return false;
    }
    const bool bounded = vr_db_transaction_query(transaction,
        "SELECT set_config('lock_timeout','1s',true),set_config('statement_timeout','3s',true)",
        0, NULL, &result, error);
    vr_db_result_free(result);
    result = NULL;
    if (!bounded || !vr_db_transaction_query_prepared(transaction, query, 4, parameters, &result, error)) {
        vr_db_transaction_rollback(transaction);
        return false;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        vr_db_result_free(result);
        return false;
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "storage settings query returned no row");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > 4U * 1024U * 1024U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "storage settings response exceeds the limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy storage settings response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    vr_db_result_free(result);
    *json = copy;
    *json_length = length;
    vr_error_clear(error);
    return true;
}

bool vr_settings_remote_api_json(vr_db_pool *database, char **json,
                                 size_t *json_length, vr_error *error) {
    static const char query[] =
        "SELECT jsonb_build_object('token_set',CASE"
        " WHEN jsonb_typeof(value_json->'token_hash')='string' THEN"
        " COALESCE(NULLIF(regexp_replace(value_json->>'token_hash',"
        " '^[[:space:]]+|[[:space:]]+$','','g'),''),'')<>'' ELSE false END,"
        " 'token_updated_at',CASE WHEN jsonb_typeof(value_json->'token_updated_at')='string'"
        " AND value_json->>'token_updated_at'<>'' THEN value_json->>'token_updated_at' ELSE NULL END,"
        " 'endpoint_path','/remote/auto/youtube','http_method','POST',"
        " 'authorization_header','Authorization','idempotency_header','Idempotency-Key')::text"
        " FROM (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='remote.api'),"
        " '{}'::jsonb) AS value_json) settings";
    vr_db_result *result = NULL;
    const char *raw;
    size_t length = 0U;
    char *copy;

    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid remote API settings query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_db_query_prepared(database, query, 0, NULL, &result, error)) {
        return false;
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings query returned no row");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > 4U * 1024U * 1024U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "remote API settings response exceeds the limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy remote API settings response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    vr_db_result_free(result);
    *json = copy;
    *json_length = length;
    vr_error_clear(error);
    return true;
}
