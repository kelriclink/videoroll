#include "videoroll/management.h"

#include "videoroll/json.h"

#include <curl/curl.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_MANAGEMENT_JSON_LIMIT (4U * 1024U * 1024U)
#define VR_MANAGEMENT_BODY_LIMIT (2U * 1024U * 1024U)

static bool copy_json_result(const vr_db_result *result, char **json,
                             size_t *json_length, vr_error *error) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (result == NULL || json == NULL || json_length == NULL ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) == 0U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "management query returned no JSON result");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > VR_MANAGEMENT_JSON_LIMIT) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "management response exceeds the configured byte limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy management response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool query_json(vr_db_pool *database, const char *sql, int count,
                       const char *const parameters[], char **json,
                       size_t *json_length, vr_error *error) {
    vr_db_result *result = NULL;
    bool succeeded;
    if (!vr_db_query_params(database, sql, count, parameters, &result, error)) {
        return false;
    }
    succeeded = copy_json_result(result, json, json_length, error);
    vr_db_result_free(result);
    return succeeded;
}

bool vr_management_trim_unicode_space(const char *value, size_t length,
                                      size_t *start, size_t *trimmed_length) {
    int32_t left = 0;
    int32_t right;
    if (value == NULL || start == NULL || trimmed_length == NULL ||
        length > (size_t)INT32_MAX) return false;
    right = (int32_t)length;
    while (left < right) {
        int32_t cursor = left;
        UChar32 character;
        U8_NEXT((const uint8_t *)value, cursor, right, character);
        if (character < 0 || !u_isUWhiteSpace(character)) break;
        left = cursor;
    }
    while (right > left) {
        int32_t cursor = right;
        UChar32 character;
        U8_PREV((const uint8_t *)value, left, cursor, character);
        if (character < 0 || !u_isUWhiteSpace(character)) break;
        right = cursor;
    }
    *start = (size_t)left;
    *trimmed_length = (size_t)(right - left);
    return true;
}

static bool url_is_allowed(const char *value) {
    CURLU *url = curl_url();
    char *scheme = NULL;
    char *host = NULL;
    char *username = NULL;
    char *password = NULL;
    char *query = NULL;
    char *fragment = NULL;
    CURLUcode result;
    bool allowed = false;
    if (value == NULL || strchr(value, '?') != NULL || strchr(value, '#') != NULL) {
        return false;
    }
    if (url == NULL) return false;
    result = curl_url_set(url, CURLUPART_URL, value, 0U);
    if (result != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) goto done;
    if ((strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0) ||
        host[0] == '\0') goto done;
    result = curl_url_get(url, CURLUPART_USER, &username, 0U);
    if (result == CURLUE_OK && username[0] != '\0') goto done;
    if (result != CURLUE_OK && result != CURLUE_NO_USER) goto done;
    result = curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (result != CURLUE_NO_PASSWORD) goto done;
    result = curl_url_get(url, CURLUPART_QUERY, &query, 0U);
    if (result != CURLUE_NO_QUERY) goto done;
    result = curl_url_get(url, CURLUPART_FRAGMENT, &fragment, 0U);
    if (result != CURLUE_NO_FRAGMENT) goto done;
    allowed = true;
done:
    curl_free(scheme);
    curl_free(host);
    curl_free(username);
    curl_free(password);
    curl_free(query);
    curl_free(fragment);
    curl_url_cleanup(url);
    return allowed;
}

bool vr_management_dubbing_summary_json(vr_db_pool *database, char **json,
                                        size_t *json_length, vr_error *error) {
    static const char query[] =
        "WITH recent_rows AS ("
        " SELECT id,task_id,status,progress,output_json->'youdub'->>'stage' AS stage,"
        " error_message,created_at FROM dubbing_jobs"
        " WHERE request_json->>'model_path' IN ('youdub:voxcpm2','youdub:moss-tts')"
        " ORDER BY created_at DESC LIMIT 40"
        "), counts AS ("
        " SELECT COUNT(*) FILTER(WHERE status='queued')::bigint AS queued,"
        " COUNT(*) FILTER(WHERE status IN ('queued','preparing','synthesizing','aligning',"
        " 'mixing','rendering','pause_requested','cancel_requested'))::bigint AS active,"
        " COUNT(*) FILTER(WHERE status='failed')::bigint AS failed"
        " FROM recent_rows"
        "), all_counts AS ("
        " SELECT COUNT(*) FILTER(WHERE status='queued')::bigint AS queued,"
        " COUNT(*) FILTER(WHERE status IN ('queued','preparing','synthesizing','aligning',"
        " 'mixing','rendering','pause_requested','cancel_requested'))::bigint AS active"
        " FROM dubbing_jobs"
        " WHERE request_json->>'model_path' IN ('youdub:voxcpm2','youdub:moss-tts')"
        "), recent AS ("
        " SELECT COALESCE(jsonb_agg(jsonb_build_object('id',id::text,'task_id',task_id::text,"
        " 'status',status,'progress',progress,'stage',stage,'error',error_message,"
        " 'created_at',created_at) ORDER BY created_at DESC),'[]'::jsonb) AS value"
        " FROM (SELECT * FROM recent_rows ORDER BY created_at DESC LIMIT 12) rows"
        ")"
        " SELECT jsonb_build_object('queued',a.queued,'running',GREATEST(a.active-a.queued,0),"
        " 'failed',r.failed,'recent',recent.value)::text"
        " FROM all_counts a CROSS JOIN counts r CROSS JOIN recent";
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid dubbing summary query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    return query_json(database, query, 0, NULL, json, json_length, error);
}

bool vr_management_render_server_url(vr_db_pool *database,
                                     const char *request_origin,
                                     char **server_url,
                                     size_t *server_url_length,
                                     vr_error *error) {
    static const char stored_query[] =
        "SELECT CASE WHEN jsonb_typeof(value_json->'server_url')='string'"
        " THEN value_json->>'server_url' END FROM app_settings"
        " WHERE key='render_worker_connection'";
    vr_db_result *stored = NULL;
    size_t length = 0U;
    size_t start = 0U;
    size_t trimmed_length = 0U;
    char *selected = NULL;
    if (database == NULL || request_origin == NULL || server_url == NULL ||
        server_url_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render server URL query");
        return false;
    }
    *server_url = NULL;
    *server_url_length = 0U;
    if (!vr_db_query_params(database, stored_query, 0, NULL, &stored, error)) return false;
    if (vr_db_result_rows(stored) > 0U && !vr_db_result_is_null(stored, 0U, 0U)) {
        const char *raw = vr_db_result_value(stored, 0U, 0U, &length);
        if (raw == NULL || length > VR_MANAGEMENT_JSON_LIMIT ||
            !vr_management_trim_unicode_space(raw, length, &start, &trimmed_length)) {
            vr_db_result_free(stored);
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "stored render connection URL exceeds its limit");
            return false;
        }
        if (trimmed_length > 0U) {
            selected = malloc(trimmed_length + 1U);
            if (selected == NULL) {
                vr_db_result_free(stored);
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to copy render connection URL");
                return false;
            }
            memcpy(selected, raw + start, trimmed_length);
            selected[trimmed_length] = '\0';
        }
    }
    vr_db_result_free(stored);
    if (selected == NULL) {
        const size_t origin_length = strlen(request_origin);
        selected = malloc(origin_length + 1U);
        if (selected == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy request render server URL");
            return false;
        }
        memcpy(selected, request_origin, origin_length + 1U);
        trimmed_length = origin_length;
    }
    *server_url = selected;
    *server_url_length = trimmed_length;
    return true;
}

bool vr_management_render_connection_json(vr_db_pool *database,
                                          const char *request_origin,
                                          char **json, size_t *json_length,
                                          vr_error *error) {
    static const char response_query[] =
        "SELECT jsonb_build_object('server_url',$1::text,"
        " 'worker_api_path','/api/render-workers/v1','protocol_version',1)::text";
    char *server_url = NULL;
    size_t server_url_length = 0U;
    const char *parameters[1];
    bool succeeded;
    if (json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render connection query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_management_render_server_url(database, request_origin,
                                         &server_url, &server_url_length, error)) {
        return false;
    }
    (void)server_url_length;
    parameters[0] = server_url;
    succeeded = query_json(database, response_query, 1, parameters,
                           json, json_length, error);
    free(server_url);
    return succeeded;
}

bool vr_management_render_connection_update_json(vr_db_pool *database,
                                                 const char *request_body,
                                                 size_t request_body_length,
                                                 char **json,
                                                 size_t *json_length,
                                                 vr_error *error) {
    static const char query[] =
        "INSERT INTO app_settings(key,value_json,version)"
        " VALUES('render_worker_connection',jsonb_build_object('server_url',$1::text),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,"
        " version=app_settings.version+1,updated_at=now()"
        " RETURNING jsonb_build_object('server_url',$1::text,"
        " 'worker_api_path','/api/render-workers/v1','protocol_version',1)::text";
    vr_json_document *document = NULL;
    const char *raw = NULL;
    size_t raw_length = 0U;
    size_t start = 0U;
    size_t cleaned_length = 0U;
    char *cleaned = NULL;
    const char *parameters[1];
    bool succeeded = false;
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid render connection update arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (request_body == NULL || request_body_length == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "invalid render connection JSON body");
        return false;
    }
    if (!vr_json_parse(request_body, request_body_length, VR_MANAGEMENT_BODY_LIMIT,
                       &document, error)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "invalid render connection JSON body");
        return false;
    }
    if (!vr_json_root_is_object(document) ||
        !vr_json_object_string(document, "server_url", &raw, &raw_length) ||
        memchr(raw, '\0', raw_length) != NULL ||
        !vr_management_trim_unicode_space(raw, raw_length, &start, &cleaned_length)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "server_url must be a string");
        goto done;
    }
    while (cleaned_length > 0U && raw[start + cleaned_length - 1U] == '/') {
        --cleaned_length;
    }
    if (cleaned_length == 0U || cleaned_length > 512U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "server_url must be an absolute http(s) URL without credentials");
        goto done;
    }
    cleaned = malloc(cleaned_length + 1U);
    if (cleaned == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate render connection URL");
        goto done;
    }
    memcpy(cleaned, raw + start, cleaned_length);
    cleaned[cleaned_length] = '\0';
    if (!url_is_allowed(cleaned)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid server_url");
        goto done;
    }
    parameters[0] = cleaned;
    succeeded = query_json(database, query, 1, parameters,
                           json, json_length, error);
done:
    free(cleaned);
    vr_json_document_free(document);
    return succeeded;
}
