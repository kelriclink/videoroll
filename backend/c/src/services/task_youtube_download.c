#define _POSIX_C_SOURCE 200809L

#include "videoroll/task_youtube_download.h"

#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "videoroll/youtube_meta.h"
#include "videoroll/youtube_sources.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char publication_fence_sql[] =
    "SELECT"
    " EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND ("
    "   (stage='publish' AND (state IN ('pending','running','awaiting','unknown')"
    "     OR (state='succeeded' AND COALESCE(result->>'skipped','')='')))"
    "   OR (stage='sau_publish' AND state IN ('queued','dispatching','accepted','submitted','published','unknown'))))"
    " OR (EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid"
    "      AND runtime_engine='rust-task-cutover' AND status='completed')"
    "     AND EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    "   (state::text IN ('draft','submitting','submitted','published','unknown')"
    "    OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
    "    OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))";

static bool response_json(vr_db_transaction *transaction, const char *sql,
                          int parameter_count, const char *const parameters[],
                          char **json, vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    size_t length;
    bool okay = false;
    if (!vr_db_transaction_query(transaction, sql, parameter_count, parameters,
                                 &result, error)) return false;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 1U ||
        (value = vr_db_result_value(result, 0U, 0U, &length)) == NULL ||
        (*json = malloc(length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to serialize YouTube download response");
    } else {
        memcpy(*json, value, length);
        (*json)[length] = '\0';
        okay = true;
    }
    vr_db_result_free(result);
    return okay;
}

static bool task_status_json(vr_db_transaction *transaction, const char *task_id,
                             const char *status, char **json, vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'status',$2::text)::text";
    return response_json(transaction, sql, 2,
                         (const char *const[]){task_id, status}, json, error);
}

static bool structured_conflict(vr_db_transaction *transaction,
                                const char *code, const char *message,
                                char **json, vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('detail',jsonb_build_object('code',$1::text,"
        "'message',$2::text))::text";
    return response_json(transaction, sql, 2,
                         (const char *const[]){code, message}, json, error);
}

static bool plain_error(vr_db_transaction *transaction, const char *prefix,
                        const char *message, char **json, vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('detail',$1::text||$2::text)::text";
    return response_json(transaction, sql, 2,
                         (const char *const[]){prefix, message}, json, error);
}

static int valid_media(const char *storage_root, const char *storage_key,
                       vr_error *error) {
    uint64_t file_size = 0U;
    int descriptor = vr_storage_open_file(storage_root, storage_key,
                                          &file_size, error);
    if (descriptor < 0) {
        if (error->code == VR_ERROR_NOT_FOUND) {
            vr_error_clear(error);
            return 0;
        }
        return -1;
    }
    (void)close(descriptor);
    vr_error_clear(error);
    return file_size > 0U ? 1 : 0;
}

static bool database_json(vr_db_pool *database, const char *sql, int count,
                          const char *const parameters[], char **json,
                          vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    size_t length;
    bool okay = false;
    if (!vr_db_query_params(database, sql, count, parameters, &result, error)) return false;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 1U ||
        (value = vr_db_result_value(result, 0U, 0U, &length)) == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download response query returned an invalid result");
    } else if ((*json = malloc(length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate YouTube download response");
    } else {
        memcpy(*json, value, length);
        (*json)[length] = '\0';
        okay = true;
    }
    vr_db_result_free(result);
    return okay;
}

static int direct_error(vr_db_pool *database, unsigned int status,
                        const char *prefix, const char *message,
                        char **json, vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('detail',$1::text||$2::text)::text";
    if (!database_json(database, sql, 2,
            (const char *const[]){prefix, message}, json, error)) return 500;
    return (int)status;
}

static int direct_download_conflict(vr_db_pool *database, const char *code,
                                    const char *message, char **json,
                                    vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('detail',jsonb_build_object('code',$1::text,"
        "'message',$2::text))::text";
    if (!database_json(database, sql, 2,
            (const char *const[]){code, message}, json, error)) return 500;
    return 409;
}

static int latest_asset_json(vr_db_pool *database, const char *task_id,
                             const char *kind, char **asset_json,
                             vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('id',id,'kind',kind::text,"
        "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,"
        "'duration_ms',duration_ms,'created_at',created_at)::text"
        " FROM assets WHERE task_id=$1::uuid AND kind::text=$2::text"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *result = NULL;
    const char *value;
    size_t length;
    *asset_json = NULL;
    if (!vr_db_query_params(database, sql, 2,
            (const char *const[]){task_id, kind}, &result, error)) return -1;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube media asset lookup returned an invalid result");
        return -1;
    }
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        return 0;
    }
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || (*asset_json = malloc(length + 1U)) == NULL) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy YouTube media asset");
        return -1;
    }
    memcpy(*asset_json, value, length);
    (*asset_json)[length] = '\0';
    vr_db_result_free(result);
    return 1;
}

int vr_task_youtube_download_json(vr_db_pool *database,
                                  const vr_config *config,
                                  const char *task_id,
                                  char **json,
                                  vr_error *error) {
    static const char task_sql[] =
        "SELECT source_type::text,source_url,upper(status::text),COALESCE(runtime_owner,'')"
        " FROM tasks WHERE id=$1::uuid";
    static const char legacy_sql[] =
        "SELECT status FROM operation_inbox WHERE operation_key=$1::text LIMIT 1";
    static const char latest_job_sql[] =
        "SELECT state FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC LIMIT 1";
    static const char response_sql[] =
        "SELECT jsonb_build_object('metadata',m.doc->'metadata',"
        "'metadata_asset',(m.doc->'metadata_asset')-'task_id','video_asset',$2::jsonb,"
        "'cover_asset',COALESCE($3::jsonb,'null'::jsonb))::text"
        " FROM (SELECT $1::jsonb AS doc) m";
    vr_db_result *row = NULL;
    char *source_url = NULL;
    char *raw_asset = NULL;
    char *raw_key = NULL;
    char *cover_asset = NULL;
    char *metadata = NULL;
    char operation_key[64];
    char owner[16];
    char task_status[24];
    char source_type[24];
    char invalid_url_detail[sizeof(error->message)];
    int status = 500;
    int asset_result;
    const char *value;

    if (json != NULL) *json = NULL;
    if (database == NULL || config == NULL || task_id == NULL || json == NULL ||
        error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid YouTube download request");
        return 400;
    }
    vr_error_clear(error);
    if (!vr_db_query_params(database, task_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_db_result_free(row);
        row = NULL;
        status = direct_error(database, 404, "resource not found: ",
                              "task not found", json, error);
        goto done;
    }
    value = vr_db_result_value(row, 0U, 0U, NULL);
    if (value == NULL || strlen(value) >= sizeof(source_type)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task source type is invalid");
        goto done;
    }
    (void)snprintf(source_type, sizeof(source_type), "%s", value);
    const char *url = vr_db_result_value(row, 0U, 1U, NULL);
    if (url != NULL) {
        source_url = strdup(url);
        if (source_url == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy YouTube source URL");
            goto done;
        }
    }
    value = vr_db_result_value(row, 0U, 2U, NULL);
    if (value == NULL || strlen(value) >= sizeof(task_status)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task status is invalid");
        goto done;
    }
    (void)snprintf(task_status, sizeof(task_status), "%s", value);
    value = vr_db_result_value(row, 0U, 3U, NULL);
    if (value == NULL || strlen(value) >= sizeof(owner)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task owner is invalid");
        goto done;
    }
    (void)snprintf(owner, sizeof(owner), "%s", value);
    vr_db_result_free(row);
    row = NULL;
    if (strcmp(source_type, "youtube") != 0) {
        status = direct_error(database, 404, "resource not found: ",
                              "YouTube task not found", json, error);
        goto done;
    }
    if (source_url == NULL) {
        status = direct_error(database, 400, "invalid input: ",
                              "missing YouTube source URL", json, error);
        goto done;
    }
    char video_id[12];
    if (!vr_youtube_video_id_from_url(source_url, video_id, error)) {
        (void)snprintf(invalid_url_detail, sizeof(invalid_url_detail), "%s",
                       error->message);
        status = direct_error(database, 400, "invalid input: ",
                              invalid_url_detail, json, error);
        goto done;
    }
    (void)video_id;

    (void)snprintf(operation_key, sizeof(operation_key), "youtube-download:%s", task_id);
    if (!vr_db_query_params(database, legacy_sql, 1,
            (const char *const[]){operation_key}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 1U) {
        value = vr_db_result_value(row, 0U, 0U, NULL);
        if (value != NULL && (strcmp(value, "unknown") == 0 ||
            strcmp(value, "pending") == 0 || strcmp(value, "processing") == 0)) {
            vr_db_result_free(row);
            row = NULL;
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_IN_PROGRESS",
                "legacy Python YouTube download still owns or may own this operation; reconcile it before Rust execution",
                json, error);
            goto done;
        }
    }
    vr_db_result_free(row);
    row = NULL;

    asset_result = latest_asset_json(database, task_id, "video_raw",
                                     &raw_asset, error);
    if (asset_result < 0) goto done;
    if (asset_result == 1) {
        vr_json_document *document = NULL;
        if (!vr_json_parse(raw_asset, strlen(raw_asset), 2U * 1024U * 1024U,
                           &document, error)) goto done;
        vr_json_value root = vr_json_root_value(document);
        const char *key;
        size_t key_length;
        vr_json_value key_value = vr_json_object_get_value(document, root, "storage_key");
        if (!vr_json_value_is_string(document, key_value, &key, &key_length)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_INTERNAL, "raw asset has no storage key");
            goto done;
        }
        raw_key = strndup(key, key_length);
        vr_json_document_free(document);
        if (raw_key == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy raw asset key");
            goto done;
        }
        int present = valid_media(config->storage_root, raw_key, error);
        if (present < 0) {
            status = error->code == VR_ERROR_INVALID_ARGUMENT ? 400 : 500;
            goto done;
        }
        if (present > 0) {
            status = vr_task_youtube_metadata_fetch(database, config, task_id,
                                                    &metadata, error);
            if (status != 200 || metadata == NULL) goto done;
            asset_result = latest_asset_json(database, task_id, "cover_image",
                                             &cover_asset, error);
            if (asset_result < 0) goto done;
            if (asset_result == 1) {
                vr_json_document *cover_doc = NULL;
                if (!vr_json_parse(cover_asset, strlen(cover_asset),
                                   2U * 1024U * 1024U, &cover_doc, error)) goto done;
                vr_json_value cover_root = vr_json_root_value(cover_doc);
                const char *cover_key;
                size_t cover_key_length;
                vr_json_value cover_key_value =
                    vr_json_object_get_value(cover_doc, cover_root, "storage_key");
                char *cover_key_copy = NULL;
                if (vr_json_value_is_string(cover_doc, cover_key_value,
                                            &cover_key, &cover_key_length))
                    cover_key_copy = strndup(cover_key, cover_key_length);
                vr_json_document_free(cover_doc);
                if (cover_key_copy == NULL) {
                    vr_error_set(error, VR_ERROR_INTERNAL,
                                 "cover asset has no storage key");
                    goto done;
                }
                present = valid_media(config->storage_root, cover_key_copy, error);
                free(cover_key_copy);
                if (present < 0) {
                    status = error->code == VR_ERROR_INVALID_ARGUMENT ? 400 : 500;
                    goto done;
                }
                if (present == 0) {
                    free(cover_asset);
                    cover_asset = NULL;
                }
            }
            if (!database_json(database, response_sql, 3,
                    (const char *const[]){metadata, raw_asset, cover_asset},
                    json, error)) goto done;
            status = 200;
            goto done;
        }
    }

    if (strcmp(task_status, "PUBLISHED") == 0 ||
        strcmp(task_status, "PUBLISHING") == 0 ||
        strcmp(task_status, "CANCELED") == 0) {
        status = direct_error(database, 409, "conflict: ",
                              "terminal task cannot download media", json, error);
        goto done;
    }
    if (!vr_db_query_params(database, latest_job_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 1U) {
        value = vr_db_result_value(row, 0U, 0U, NULL);
        if (value == NULL) {
            vr_error_set(error, VR_ERROR_INTERNAL, "download receipt state is missing");
            goto done;
        }
        if (strcmp(value, "succeeded") == 0 || strcmp(value, "unknown") == 0) {
            bool succeeded = strcmp(value, "succeeded") == 0;
            vr_db_result_free(row);
            row = NULL;
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_RESULT_RECOVERING",
                succeeded
                    ? "download succeeded but media object is unavailable; reconcile storage before retry"
                    : "download result uncertain; reconcile before retry",
                json, error);
            goto done;
        }
        if (strcmp(value, "pending") == 0 || strcmp(value, "running") == 0 ||
            strcmp(value, "awaiting") == 0) {
            vr_db_result_free(row);
            row = NULL;
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_IN_PROGRESS", "youtube download is already in progress",
                json, error);
            goto done;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (strcmp(owner, "rust") != 0) {
        status = direct_error(database, 404, "resource not found: ",
                              "V2-owned task not found", json, error);
        goto done;
    }
    status = direct_error(database, 501, "", "C YouTube download executor is not migrated yet",
                          json, error);
done:
    vr_db_result_free(row);
    free(source_url);
    free(raw_asset);
    free(raw_key);
    free(cover_asset);
    free(metadata);
    if (status >= 500 && *json == NULL && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube download failed");
    return status;
}

int vr_task_youtube_download_enqueue_json(vr_db_pool *database,
                                          const char *storage_root,
                                          const char *task_id,
                                          char **json,
                                          vr_error *error) {
    static const char task_sql[] =
        "SELECT source_type::text,upper(status::text),runtime_owner"
        " FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char legacy_sql[] =
        "SELECT status FROM operation_inbox WHERE operation_key=$1::text LIMIT 1";
    static const char latest_job_sql[] =
        "SELECT j.state FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.stage='download'"
        " ORDER BY w.generation DESC,j.created_at DESC LIMIT 1";
    static const char latest_asset_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char latest_workflow_sql[] =
        "SELECT state,current_stage,configuration @> $2::jsonb"
        " FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char overrides[] =
        "{\"manual_download_only\":true,\"manual_download_enqueued\":true,"
        "\"legacy_auto_runtime_profile\":false,\"auto_publish\":false,"
        "\"auto_publish_platforms\":[],\"auto_dub_p2\":false}";
    static const char insert_sql[] =
        "WITH previous AS (SELECT generation,configuration FROM vr2_workflows"
        " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM previous),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM previous),'{}'::jsonb) AS configuration),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','download',"
        " (configuration-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2',"
        " 'post_publish_auto_append']::text[])||$2::jsonb FROM base"
        " RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,"
        " task_id,stage,generation,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),'vr2:'||id::text||':download:'||generation::text,"
        " 'pending','{}'::jsonb,id,$1::uuid,'download',generation,4,'rust-v2'"
        " FROM workflow RETURNING id,workflow_id),"
        " task AS (UPDATE tasks SET status='created'::task_status,error_code=NULL,"
        " error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        " jsonb_build_object('generation',generation,'stage','download') FROM workflow)"
        " SELECT jsonb_build_object('task_id',$1::uuid,'status','queued')::text FROM job";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    int status = 500;
    const char *value;
    char operation_key[64];

    if (json != NULL) *json = NULL;
    if (database == NULL || storage_root == NULL || task_id == NULL ||
        json == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid YouTube download enqueue request");
        return 400;
    }
    vr_error_clear(error);
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!vr_db_transaction_query(transaction, task_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_columns(result) != 3U || vr_db_result_rows(result) > 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download task lookup returned an invalid result");
        goto done;
    }
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        result = NULL;
        if (!structured_conflict(transaction, "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
                "YouTube task not found", json, error)) goto done;
        status = 409;
        goto done;
    }
    const char *source_type = vr_db_result_value(result, 0U, 0U, NULL);
    const char *task_status = vr_db_result_value(result, 0U, 1U, NULL);
    const char *runtime_owner = vr_db_result_value(result, 0U, 2U, NULL);
    if (source_type == NULL || task_status == NULL || runtime_owner == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download task fields are incomplete");
        goto done;
    }
    if (strcmp(source_type, "youtube") != 0 ||
        strcmp(task_status, "PUBLISHED") == 0 ||
        strcmp(task_status, "PUBLISHING") == 0 ||
        strcmp(task_status, "CANCELED") == 0 ||
        strcmp(task_status, "FAILED") == 0) {
        vr_db_result_free(result);
        result = NULL;
        if (!structured_conflict(transaction, "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
                "task is not an eligible YouTube automatic download", json, error)) goto done;
        status = 409;
        goto done;
    }
    char owner_copy[16];
    (void)snprintf(owner_copy, sizeof(owner_copy), "%s", runtime_owner);
    vr_db_result_free(result);
    result = NULL;

    (void)snprintf(operation_key, sizeof(operation_key), "youtube-download:%s", task_id);
    if (!vr_db_transaction_query(transaction, legacy_sql, 1,
            (const char *const[]){operation_key}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        value = vr_db_result_value(result, 0U, 0U, NULL);
        if (value != NULL && (strcmp(value, "pending") == 0 ||
            strcmp(value, "queued") == 0 || strcmp(value, "processing") == 0 ||
            strcmp(value, "unknown") == 0)) {
            vr_db_result_free(result);
            result = NULL;
            if (!structured_conflict(transaction, "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
                    "historical download ownership must be reconciled", json, error)) goto done;
            status = 409;
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, latest_job_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) > 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "latest YouTube download lookup returned too many jobs");
        goto done;
    }
    if (vr_db_result_rows(result) == 1U) {
        value = vr_db_result_value(result, 0U, 0U, NULL);
        if (value == NULL) {
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "latest YouTube download state is missing");
            goto done;
        }
        if (strcmp(value, "succeeded") == 0) {
            vr_db_result_free(result);
            result = NULL;
            if (!vr_db_transaction_query(transaction, latest_asset_sql, 1,
                    (const char *const[]){task_id}, &result, error)) goto done;
            const char *raw_key = vr_db_result_value(result, 0U, 0U, NULL);
            bool has_raw_key = raw_key != NULL;
            char *raw_copy = raw_key == NULL ? NULL : strdup(raw_key);
            vr_db_result_free(result);
            result = NULL;
            if (has_raw_key && raw_copy == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to copy raw video key");
                goto done;
            }
            int media = raw_copy == NULL ? 0 : valid_media(storage_root, raw_copy, error);
            free(raw_copy);
            if (media < 0) goto done;
            if (media == 1) {
                if (!task_status_json(transaction, task_id, "completed", json, error)) goto done;
                status = 200;
                goto done;
            }
            if (!plain_error(transaction, "conflict: ",
                    "successful download has missing media; reconcile storage before retry",
                    json, error)) goto done;
            status = 409;
            goto done;
        }
        if (strcmp(value, "pending") == 0 || strcmp(value, "running") == 0 ||
            strcmp(value, "awaiting") == 0) {
            if (!task_status_json(transaction, task_id, "queued", json, error)) goto done;
            status = 200;
            goto done;
        }
        if (strcmp(value, "unknown") == 0) {
            if (!plain_error(transaction, "conflict: ",
                    "download state is uncertain; resolve before retry", json, error)) goto done;
            status = 409;
            goto done;
        }
        if (strcmp(value, "failed") == 0) {
            vr_db_result_free(result);
            result = NULL;
            if (!structured_conflict(transaction, "YOUTUBE_DOWNLOAD_RETRIES_EXHAUSTED",
                    "download failed after bounded retries; inspect task error", json, error)) goto done;
            status = 409;
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(owner_copy, "rust") != 0) {
        if (!plain_error(transaction, "resource not found: ",
                         "V2-owned task not found", json, error)) goto done;
        status = 404;
        goto done;
    }

    if (!vr_db_transaction_query(transaction, latest_workflow_sql, 2,
            (const char *const[]){task_id, overrides}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 3U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "latest YouTube workflow lookup returned an invalid result");
        goto done;
    }
    if (vr_db_result_rows(result) == 1U) {
        const char *flow_state = vr_db_result_value(result, 0U, 0U, NULL);
        const char *stage = vr_db_result_value(result, 0U, 1U, NULL);
        const char *matches = vr_db_result_value(result, 0U, 2U, NULL);
        if (flow_state != NULL && strcmp(flow_state, "unknown") == 0) {
            vr_db_result_free(result);
            result = NULL;
            if (!plain_error(transaction, "conflict: ",
                    "uncertain external workflow must be reconciled first", json, error)) goto done;
            status = 409;
            goto done;
        }
        if (flow_state != NULL && strcmp(flow_state, "running") == 0 &&
            stage != NULL && strcmp(stage, "download") == 0 &&
            matches != NULL && strcmp(matches, "t") == 0) {
            vr_db_result_free(result);
            result = NULL;
            if (!task_status_json(transaction, task_id, "queued", json, error)) goto done;
            status = 200;
            goto done;
        }
        if (flow_state != NULL && (strcmp(flow_state, "running") == 0 ||
                                   strcmp(flow_state, "paused") == 0)) {
            vr_db_result_free(result);
            result = NULL;
            if (!plain_error(transaction, "conflict: ",
                    "another workflow is active or paused; stop or resume it before restarting",
                    json, error)) goto done;
            status = 409;
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, publication_fence_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || (strcmp(value, "t") != 0 && strcmp(value, "f") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download publication fence returned an invalid result");
        goto done;
    }
    if (strcmp(value, "t") == 0) {
        vr_db_result_free(result);
        result = NULL;
        if (!plain_error(transaction, "conflict: ",
                "a queued, successful or uncertain publication blocks restart; verify external outcome first",
                json, error)) goto done;
        status = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, insert_sql, 2,
            (const char *const[]){task_id, overrides}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 1U) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "download stage was not persisted");
        goto done;
    }
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || (*json = strdup(value)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy queued download response");
        goto done;
    }
    status = 200;
done:
    vr_db_result_free(result);
    if (transaction != NULL) {
        if (status == 200) {
            if (!vr_db_transaction_commit(transaction, error)) {
                transaction = NULL;
                free(*json);
                *json = NULL;
                return 500;
            }
        } else {
            vr_db_transaction_rollback(transaction);
        }
    }
    if (status >= 500 && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube download enqueue failed");
    return status;
}
