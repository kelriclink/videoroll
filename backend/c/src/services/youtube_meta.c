#define _GNU_SOURCE

#include "videoroll/youtube_meta.h"

#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"

#include <curl/curl.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_YOUTUBE_METADATA_LIMIT (64U * 1024U * 1024U)
#define VR_YOUTUBE_DESCRIPTION_LIMIT 30000U

static bool trim_title(const char *text, size_t length, const char **trimmed,
                       size_t *trimmed_length, size_t *characters) {
    int32_t offset = 0;
    size_t first = length;
    size_t last = 0U;
    size_t count = 0U;
    if (length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        int32_t beginning = offset;
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        if (!u_isUWhiteSpace(codepoint)) {
            if (first == length) first = (size_t)beginning;
            last = (size_t)offset;
            ++count;
        }
    }
    *trimmed = first == length ? text + length : text + first;
    *trimmed_length = first == length ? 0U : last - first;
    *characters = count;
    return true;
}

static bool utf8_prefix(const char *text, size_t length, size_t limit,
                        size_t *prefix_length) {
    int32_t offset = 0;
    size_t characters = 0U;
    if (length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length && characters < limit) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        ++characters;
    }
    *prefix_length = (size_t)offset;
    return true;
}

static bool allowed_youtube_url(const char *text, vr_error *error) {
    static const char *const hosts[] = {
        "youtube.com", "www.youtube.com", "m.youtube.com",
        "music.youtube.com", "youtu.be", "www.youtu.be"
    };
    CURLU *url = NULL;
    char *scheme = NULL, *host = NULL, *user = NULL, *password = NULL;
    bool allowed = false;
    if (!vr_curl_runtime_init(error)) return false;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube URL");
        return false;
    }
    if (curl_url_set(url, CURLUPART_URL, text, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "source must use HTTP(S)");
        goto done;
    }
    for (size_t i = 0U; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        if (strcasecmp(host, hosts[i]) == 0) allowed = true;
    }
    if (!allowed) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "only YouTube video sources are accepted");
        goto done;
    }
    if ((user != NULL && user[0] != '\0') || password != NULL) {
        allowed = false;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "credentials in URL are not supported");
        goto done;
    }
    vr_error_clear(error);
done:
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(password);
    curl_url_cleanup(url);
    return allowed;
}

static bool set_optional_string(vr_json_document *output,
                                const vr_json_document *metadata,
                                const char *field, vr_error *error) {
    vr_json_value value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), field);
    const char *text = NULL;
    size_t length = 0U;
    if (value != NULL && vr_json_value_is_string(metadata, value, &text, &length))
        return vr_json_object_copy_value(output, field, metadata, value, error);
    return vr_json_object_set_null(output, field, error);
}

static int error_status(const vr_error *error) {
    if (error->code == VR_ERROR_INVALID_ARGUMENT) return 400;
    if (error->code == VR_ERROR_NOT_FOUND) return 404;
    return 500;
}

int vr_task_youtube_metadata(vr_db_pool *database, const char *storage_root,
                             const char *task_id, char **response,
                             vr_error *error) {
    static const char task_sql[] =
        "SELECT source_type::text,source_url FROM tasks WHERE id=$1::uuid";
    static const char asset_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid"
        " AND kind='metadata_json'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *task = NULL, *asset = NULL;
    vr_json_document *metadata = NULL, *output = NULL;
    char *bytes = NULL;
    size_t bytes_length = 0U;
    int status = 500;
    *response = NULL;
    if (!vr_db_query_params(database, task_sql, 1,
            (const char *const[]){task_id}, &task, error)) goto done;
    if (vr_db_result_rows(task) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        status = 404;
        goto done;
    }
    const char *source_type = vr_db_result_value(task, 0U, 0U, NULL);
    if (source_type == NULL || strcmp(source_type, "youtube") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "not a YouTube task");
        status = 400;
        goto done;
    }
    const char *fallback_url = vr_db_result_value(task, 0U, 1U, NULL);
    if (fallback_url == NULL) fallback_url = "";
    vr_db_result_free(task);
    task = NULL;
    if (!vr_db_query_params(database, asset_sql, 1,
            (const char *const[]){task_id}, &asset, error)) goto done;
    if (vr_db_result_rows(asset) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "YouTube metadata not fetched");
        status = 404;
        goto done;
    }
    const char *storage_key = vr_db_result_value(asset, 0U, 0U, NULL);
    if (!vr_storage_read_file(storage_root, storage_key, VR_YOUTUBE_METADATA_LIMIT,
                              &bytes, &bytes_length, error)) {
        status = error_status(error);
        goto done;
    }
    if (!vr_json_parse(bytes, bytes_length, VR_YOUTUBE_METADATA_LIMIT,
                       &metadata, error) || !vr_json_root_is_object(metadata)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cached YouTube metadata corrupt");
        status = 400;
        goto done;
    }
    const char *raw_title = NULL, *title = NULL;
    size_t raw_title_length = 0U, title_length = 0U, title_characters = 0U;
    if (!vr_json_object_string(metadata, "title", &raw_title, &raw_title_length) ||
        !trim_title(raw_title, raw_title_length, &title, &title_length, &title_characters) ||
        title_characters == 0U || title_characters > 1000U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube metadata title missing or too long");
        status = 400;
        goto done;
    }
    vr_json_value webpage_value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), "webpage_url");
    const char *webpage_url = fallback_url;
    size_t webpage_length = strlen(fallback_url);
    const char *metadata_url = NULL;
    size_t metadata_url_length = 0U;
    if (webpage_value != NULL &&
        vr_json_value_is_string(metadata, webpage_value, &metadata_url, &metadata_url_length) &&
        metadata_url_length != 0U) {
        webpage_url = metadata_url;
        webpage_length = metadata_url_length;
    }
    if (memchr(webpage_url, '\0', webpage_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
        status = 400;
        goto done;
    }
    char *url_copy = strndup(webpage_url, webpage_length);
    if (url_copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube metadata URL");
        goto done;
    }
    bool valid_url = allowed_youtube_url(url_copy, error);
    free(url_copy);
    if (!valid_url) {
        status = error_status(error);
        goto done;
    }
    if (!vr_json_parse("{}", 2U, 2U * 1024U * 1024U, &output, error) ||
        !vr_json_object_set_string(output, "title", title, title_length, error)) goto done;
    vr_json_value description_value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), "description");
    const char *description = "";
    size_t description_length = 0U;
    const char *metadata_description;
    size_t metadata_description_length;
    if (description_value != NULL &&
        vr_json_value_is_string(metadata, description_value,
                                &metadata_description, &metadata_description_length)) {
        description = metadata_description;
        description_length = metadata_description_length;
    }
    size_t description_prefix = 0U;
    if (!utf8_prefix(description, description_length, VR_YOUTUBE_DESCRIPTION_LIMIT,
                     &description_prefix) ||
        !vr_json_object_set_string(output, "description", description,
                                   description_prefix, error) ||
        !vr_json_object_set_string(output, "webpage_url", webpage_url,
                                   webpage_length, error) ||
        !set_optional_string(output, metadata, "uploader", error) ||
        !set_optional_string(output, metadata, "upload_date", error)) goto done;
    vr_json_value duration_value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), "duration");
    double duration = 0.0;
    if (duration_value != NULL && vr_json_value_number(metadata, duration_value, &duration) &&
        isfinite(duration) && duration >= 0.0) {
        uint64_t seconds = duration >= (double)UINT64_MAX
            ? UINT64_MAX : (uint64_t)duration;
        if (!vr_json_object_set_u64(output, "duration", seconds, error)) goto done;
    } else if (!vr_json_object_set_null(output, "duration", error)) {
        goto done;
    }
    size_t response_length = 0U;
    if (!vr_json_write(output, response, &response_length, error)) goto done;
    (void)response_length;
    status = 200;
done:
    vr_db_result_free(task);
    vr_db_result_free(asset);
    vr_json_document_free(metadata);
    vr_json_document_free(output);
    free(bytes);
    return status;
}

int vr_task_youtube_download_progress(vr_db_pool *database, const char *storage_root,
                                      const char *task_id, char **response,
                                      vr_error *error) {
    static const char task_exists_sql[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)";
    static const char progress_sql[] =
        "WITH latest AS (SELECT id,state,last_error,updated_at,lease_until"
        " FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC LIMIT 1),"
        " metrics AS (SELECT p.job_id,p.downloaded_bytes,p.total_bytes,p.speed_bytes_per_second,"
        " p.eta_seconds,p.percent FROM vr2_download_progress p JOIN latest j ON p.job_id=j.id"
        " WHERE p.task_id=$1::uuid),"
        " raw AS (SELECT storage_key,size_bytes FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1),"
        " saved AS (SELECT value_json FROM app_settings WHERE key='youtube.download_progress.'||$1::text)"
        " SELECT CASE WHEN j.id IS NULL THEN"
        " (jsonb_build_object('task_id',$1::uuid,"
        " 'status',COALESCE(s.value_json->'status',to_jsonb('idle'::text)),"
        " 'active',COALESCE(s.value_json->'active','false'::jsonb),"
        " 'progress',COALESCE(s.value_json->'progress','0'::jsonb),"
        " 'downloaded_bytes',COALESCE(s.value_json->'downloaded_bytes','0'::jsonb),"
        " 'total_bytes',COALESCE(s.value_json->'total_bytes','null'::jsonb),"
        " 'speed_bytes_per_second',COALESCE(s.value_json->'speed_bytes_per_second','null'::jsonb),"
        " 'eta_seconds',COALESCE(s.value_json->'eta_seconds','null'::jsonb),"
        " 'filename',COALESCE(s.value_json->'filename','null'::jsonb),"
        " 'error',COALESCE(s.value_json->'error','null'::jsonb),"
        " 'updated_at',COALESCE(s.value_json->'updated_at','null'::jsonb))||"
        " CASE WHEN i.status='processing' AND (i.lease_until IS NULL OR i.lease_until<=now())"
        " THEN jsonb_build_object('status','queued','active',false,"
        " 'error','Download owner lost; awaiting lease recovery','updated_at',i.updated_at)"
        " WHEN i.status IN ('queued','pending') THEN jsonb_build_object('status','queued',"
        " 'active',false,'error',i.last_error,'updated_at',i.updated_at)"
        " WHEN i.status='failed' THEN jsonb_build_object('status','failed','active',false,"
        " 'error',i.last_error)"
        " WHEN i.status='completed' THEN jsonb_build_object('status','completed','active',false,"
        " 'progress',100,'error',NULL)"
        " WHEN i.status='processing' THEN jsonb_build_object('active',true)"
        " ELSE '{}'::jsonb END)"
        " ELSE jsonb_build_object('task_id',$1::uuid,"
        " 'status',CASE WHEN j.state='pending' THEN 'queued'"
        " WHEN j.state='running' AND j.lease_until>now() AND m.percent=99 THEN 'storing'"
        " WHEN j.state='running' AND j.lease_until>now() AND m.percent=95 THEN 'processing'"
        " WHEN j.state='running' AND j.lease_until>now() THEN 'downloading'"
        " WHEN j.state='running' THEN 'queued' WHEN j.state='awaiting' THEN 'processing'"
        " WHEN j.state='succeeded' THEN 'completed'"
        " WHEN j.state IN ('failed','canceled','unknown') THEN 'failed' ELSE 'idle' END,"
        " 'active',COALESCE(j.state='running' AND j.lease_until>now(),false),"
        " 'progress',CASE WHEN j.state='succeeded' THEN 100"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN COALESCE(m.percent,0) ELSE 0 END,"
        " 'downloaded_bytes',CASE WHEN j.state='succeeded' THEN COALESCE(a.size_bytes,0)"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN COALESCE(m.downloaded_bytes,0) ELSE 0 END,"
        " 'total_bytes',CASE WHEN j.state='succeeded' THEN a.size_bytes"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed' THEN m.total_bytes"
        " ELSE NULL END,"
        " 'speed_bytes_per_second',CASE WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN m.speed_bytes_per_second ELSE NULL END,"
        " 'eta_seconds',CASE WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN m.eta_seconds ELSE NULL END,"
        " 'filename',CASE WHEN j.state='succeeded' AND a.storage_key IS NOT NULL"
        " THEN regexp_replace(a.storage_key,'^.*/','') ELSE NULL END,"
        " 'error',CASE WHEN j.state='succeeded' THEN NULL ELSE j.last_error END,"
        " 'updated_at',j.updated_at) END::text,"
        " CASE WHEN j.state='succeeded' AND a.size_bytes IS NULL AND a.storage_key IS NOT NULL"
        " THEN a.storage_key END,"
        " (j.state='succeeded' AND a.size_bytes IS NULL AND a.storage_key IS NOT NULL)::text"
        " FROM (SELECT 1) AS singleton LEFT JOIN latest j ON true"
        " LEFT JOIN metrics m ON true LEFT JOIN raw a ON true"
        " LEFT JOIN saved s ON true LEFT JOIN operation_inbox i"
        " ON i.operation_key='youtube-download:'||$1::text";
    vr_db_result *row = NULL;
    int status = 500;
    *response = NULL;
    if (!vr_db_query_params(database, task_exists_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        status = 404;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_query_params(database, progress_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download progress is unavailable");
        goto done;
    }
    const char *serialized = vr_db_result_value(row, 0U, 0U, NULL);
    size_t serialized_length = 0U;
    if (serialized == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download progress is unavailable");
        goto done;
    }
    serialized_length = strlen(serialized);
    bool stat_needed = strcmp(vr_db_result_value(row, 0U, 2U, NULL), "true") == 0;
    const char *storage_key = stat_needed ? vr_db_result_value(row, 0U, 1U, NULL) : NULL;
    if (stat_needed && storage_key != NULL) {
        uint64_t file_size = 0U;
        int descriptor = vr_storage_open_file(storage_root, storage_key, &file_size, error);
        if (descriptor < 0) goto done;
        (void)close(descriptor);
        vr_json_document *document = NULL;
        size_t size = file_size > (uint64_t)INT64_MAX ? (size_t)INT64_MAX : (size_t)file_size;
        if (!vr_json_parse(serialized, serialized_length, 2U * 1024U * 1024U,
                           &document, error) ||
            !vr_json_object_set_i64(document, "downloaded_bytes", (int64_t)size, error) ||
            !vr_json_object_set_i64(document, "total_bytes", (int64_t)size, error) ||
            !vr_json_write(document, response, &serialized_length, error)) {
            vr_json_document_free(document);
            goto done;
        }
        vr_json_document_free(document);
    } else {
        *response = malloc(serialized_length + 1U);
        if (*response == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy download progress");
            goto done;
        }
        memcpy(*response, serialized, serialized_length + 1U);
    }
    status = 200;
done:
    vr_db_result_free(row);
    if (status != 200) {
        free(*response);
        *response = NULL;
        if (status == 500) status = error_status(error);
    }
    return status;
}
