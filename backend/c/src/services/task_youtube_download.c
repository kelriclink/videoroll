#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "videoroll/task_youtube_download.h"

#include "videoroll/json.h"
#include "videoroll/download_runtime.h"
#include "videoroll/download_recovery.h"
#include "videoroll/storage.h"
#include "videoroll/youtube_meta.h"
#include "videoroll/youtube_sources.h"
#include "youtube_asset_time.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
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
    bool exists=false,regular=false,nonempty=false;
    if (!vr_storage_probe_leaf(storage_root,storage_key,&exists,&regular,&nonempty,error)) return -1;
    /* Keep the prior conservative refusal for nonregular objects on this
       synchronous write path; do not turn a directory/device into admission. */
    if (exists && !regular) {
        vr_error_set(error,VR_ERROR_INTERNAL,"storage file is unavailable");return -1;
    }
    return nonempty?1:0;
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
        "'duration_ms',duration_ms,'created_at',"
        " CASE WHEN (" VR_YT_ASSET_TIME_GUARD("created_at") ")='ok' THEN "
        VR_YT_UTC_TIMESTAMP("created_at") " END)::text,"
        VR_YT_ASSET_TIME_GUARD("created_at")
        " FROM assets WHERE task_id=$1::uuid AND kind::text=$2::text"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *result = NULL;
    const char *value;
    size_t length;
    *asset_json = NULL;
    if (!vr_db_query_params(database, sql, 2,
            (const char *const[]){task_id, kind}, &result, error)) return -1;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 2U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube media asset lookup returned an invalid result");
        return -1;
    }
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        return 0;
    }
    const char *guard = vr_db_result_value(result, 0U, 1U, NULL);
    if (!guard || strcmp(guard,"ok")) {
        bool bounded=guard && !strcmp(guard,"bounded");
        vr_db_result_free(result);
        vr_error_set(error,bounded?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,
                     bounded?"YouTube asset timestamp exceeds qualified conversion bounds":
                     "YouTube asset timestamp cannot decode as Chrono UTC");
        return bounded?-2:-1;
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

static bool transaction_changed_one(vr_db_transaction *transaction,
                                    const char *statement, int count,
                                    const char *const parameters[],
                                    vr_error *error) {
    vr_db_result *result = NULL;
    unsigned long changed = 0UL;
    if (!vr_db_transaction_query(transaction, statement, count, parameters,
                                 &result, error)) return false;
    bool okay = vr_db_result_affected_rows(result, &changed) && changed == 1UL;
    vr_db_result_free(result);
    if (!okay && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_CONFLICT, "download evidence changed");
    return okay;
}

static bool manual_download_start(vr_db_pool *database, const char *task_id,
                                  const char *source_url, char workflow_id[37],
                                  char job_id[37], vr_error *error) {
    static const char task_lock_sql[] =
        "SELECT source_type::text,source_url,upper(status::text),COALESCE(runtime_owner,'')"
        " FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char legacy_sql[] =
        "SELECT status FROM operation_inbox WHERE operation_key=$1::text LIMIT 1";
    static const char latest_job_sql[] =
        "SELECT state FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC LIMIT 1 FOR UPDATE";
    static const char latest_workflow_sql[] =
        "SELECT state FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char overrides[] =
        "{\"manual_download_only\":true,\"legacy_auto_runtime_profile\":false,"
        "\"auto_publish\":false,\"auto_publish_platforms\":[],\"auto_dub_p2\":false}";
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
        " 'pending','{}'::jsonb,id,$1::uuid,'download',generation,1,'rust-v2' FROM workflow"
        " RETURNING id,workflow_id),"
        " task AS (UPDATE tasks SET status='created'::task_status,error_code=NULL,"
        " error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        " jsonb_build_object('generation',generation,'stage','download') FROM workflow)"
        " SELECT w.id::text,j.id::text FROM workflow w JOIN job j ON j.workflow_id=w.id";
    char operation_key[64];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    bool okay = false;
    if (database == NULL || task_id == NULL || source_url == NULL ||
        workflow_id == NULL || job_id == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid manual download start");
        return false;
    }
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!vr_db_transaction_query(transaction, task_lock_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 4U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "youtube") != 0 ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), source_url) != 0 ||
        vr_db_result_value(result, 0U, 2U, NULL) == NULL ||
        vr_db_result_value(result, 0U, 3U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 3U, NULL), "rust") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube task changed before download start");
        goto done;
    }
    const char *task_status = vr_db_result_value(result, 0U, 2U, NULL);
    if (strcmp(task_status, "PUBLISHED") == 0 ||
        strcmp(task_status, "PUBLISHING") == 0 ||
        strcmp(task_status, "CANCELED") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "terminal task cannot download media");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    (void)snprintf(operation_key, sizeof(operation_key), "youtube-download:%s", task_id);
    if (!vr_db_transaction_query(transaction, legacy_sql, 1,
            (const char *const[]){operation_key}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        const char *legacy_status = vr_db_result_value(result, 0U, 0U, NULL);
        if (legacy_status != NULL &&
            (strcmp(legacy_status, "unknown") == 0 ||
             strcmp(legacy_status, "pending") == 0 ||
             strcmp(legacy_status, "processing") == 0)) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "legacy Python YouTube download still owns this operation");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, latest_job_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        const char *state = vr_db_result_value(result, 0U, 0U, NULL);
        if (state == NULL || strcmp(state, "succeeded") == 0 ||
            strcmp(state, "unknown") == 0 || strcmp(state, "pending") == 0 ||
            strcmp(state, "running") == 0 || strcmp(state, "awaiting") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "YouTube download is already active or requires reconciliation");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, latest_workflow_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        const char *state = vr_db_result_value(result, 0U, 0U, NULL);
        if (state == NULL || strcmp(state, "unknown") == 0 ||
            strcmp(state, "running") == 0 || strcmp(state, "paused") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another workflow is active or needs reconciliation");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, publication_fence_sql, 1,
            (const char *const[]){task_id}, &result, error)) goto done;
    const char *publication_blocked = vr_db_result_value(result, 0U, 0U, NULL);
    if (publication_blocked == NULL ||
        (strcmp(publication_blocked, "t") != 0 &&
         strcmp(publication_blocked, "f") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publication fence lookup failed");
        goto done;
    }
    if (strcmp(publication_blocked, "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "publication history blocks download restart");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, insert_sql, 2,
            (const char *const[]){task_id, overrides}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) != 2U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strlen(vr_db_result_value(result, 0U, 0U, NULL)) != 36U ||
        strlen(vr_db_result_value(result, 0U, 1U, NULL)) != 36U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "manual download workflow was not persisted");
        goto done;
    }
    (void)snprintf(workflow_id, 37U, "%s",
                   vr_db_result_value(result, 0U, 0U, NULL));
    (void)snprintf(job_id, 37U, "%s",
                   vr_db_result_value(result, 0U, 1U, NULL));
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

static bool manual_download_settle(vr_db_pool *database,
                                   const vr_download_job_lease *lease,
                                   const char *storage_key, const char *sha256,
                                   uint64_t size_bytes, int64_t duration_ms,
                                   vr_error *error) {
    static const char task_lock_sql[] =
        "SELECT runtime_owner,status::text FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock_sql[] =
        "SELECT state,current_stage,generation FROM vr2_workflows"
        " WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char job_lock_sql[] =
        "SELECT state,lease_token::text,COALESCE(lease_until>clock_timestamp(),false)"
        " FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid"
        " AND stage='download' FOR UPDATE";
    static const char object_sql[] =
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')"
        " ON CONFLICT(storage_key) DO UPDATE SET checksum_sha256=excluded.checksum_sha256,"
        " size_bytes=excluded.size_bytes,state='live',updated_at=now(),"
        " retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until)"
        " WHERE storage_objects.state<>'deleting'";
    static const char ref_sql[] =
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING";
    static const char asset_insert_sql[] =
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,duration_ms)"
        " SELECT gen_random_uuid(),$1::uuid,'video_raw'::asset_kind,$2,$3,$4::bigint,$5::bigint"
        " WHERE NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind AND storage_key=$2)";
    static const char asset_update_sql[] =
        "UPDATE assets SET duration_ms=$4::bigint WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind AND storage_key=$2"
        " AND (sha256 IS NULL OR lower(sha256)=lower($3))"
        " AND (size_bytes IS NULL OR size_bytes=$5::bigint)";
    static const char task_update_sql[] =
        "UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,"
        " updated_at=now() WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND status NOT IN ('canceled'::task_status,'published'::task_status,'publishing'::task_status)";
    static const char job_update_sql[] =
        "UPDATE vr2_jobs SET state='succeeded',result=$2::jsonb,last_error=NULL,"
        " lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND workflow_id=$3::uuid AND task_id=$4::uuid"
        " AND state='running' AND lease_token=$5::uuid AND lease_until>clock_timestamp()";
    static const char workflow_update_sql[] =
        "UPDATE vr2_workflows SET state='succeeded',updated_at=now()"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND state='running'"
        " AND current_stage='download' AND generation=(SELECT generation FROM vr2_jobs WHERE id=$3::uuid)";
    static const char job_event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.succeeded',"
        " jsonb_build_object('stage','download','result',$3::jsonb))";
    static const char workflow_event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.succeeded','{}'::jsonb)";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char size_text[32];
    char duration_text[32];
    char result_json[2048];
    bool okay = false;
    if (database == NULL || lease == NULL || storage_key == NULL || sha256 == NULL ||
        error == NULL || size_bytes == 0U || size_bytes > (uint64_t)INT64_MAX ||
        duration_ms <= 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid download settlement evidence");
        return false;
    }
    (void)snprintf(size_text, sizeof(size_text), "%llu", (unsigned long long)size_bytes);
    (void)snprintf(duration_text, sizeof(duration_text), "%lld", (long long)duration_ms);
    (void)snprintf(result_json, sizeof(result_json),
                   "{\"storage_key\":\"%s\",\"sha256\":\"%s\",\"size_bytes\":%s}",
                   storage_key, sha256, size_text);
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, task_lock_sql, 1,
            (const char *const[]){lease->task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "rust") != 0 ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), "canceled") == 0 ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), "published") == 0 ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), "publishing") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "download task changed before settlement");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, workflow_lock_sql, 2,
            (const char *const[]){lease->workflow_id, lease->task_id},
            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "running") != 0 ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), "download") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "download workflow changed before settlement");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, job_lock_sql, 3,
            (const char *const[]){lease->job_id, lease->workflow_id, lease->task_id},
            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "running") != 0 ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), lease->lease_token) != 0 ||
        vr_db_result_value(result, 0U, 2U, NULL) == NULL ||
        (strcmp(vr_db_result_value(result, 0U, 2U, NULL), "t") != 0 &&
         strcmp(vr_db_result_value(result, 0U, 2U, NULL), "true") != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost before settlement");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!transaction_changed_one(transaction, object_sql, 3,
            (const char *const[]){storage_key, sha256, size_text}, error) ||
        !vr_db_transaction_query(transaction, ref_sql, 2,
            (const char *const[]){storage_key, lease->workflow_id}, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, asset_insert_sql, 5,
            (const char *const[]){lease->task_id, storage_key, sha256,
                                  size_text, duration_text}, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!transaction_changed_one(transaction, asset_update_sql, 5,
            (const char *const[]){lease->task_id, storage_key, sha256,
                                  duration_text, size_text}, error) ||
        !transaction_changed_one(transaction, task_update_sql, 1,
            (const char *const[]){lease->task_id}, error) ||
        !transaction_changed_one(transaction, job_update_sql, 5,
            (const char *const[]){lease->job_id, result_json, lease->workflow_id,
                                  lease->task_id, lease->lease_token}, error) ||
        !transaction_changed_one(transaction, workflow_update_sql, 3,
            (const char *const[]){lease->workflow_id, lease->task_id, lease->job_id}, error) ||
        !transaction_changed_one(transaction, job_event_sql, 3,
            (const char *const[]){lease->workflow_id, lease->job_id, result_json}, error) ||
        !transaction_changed_one(transaction, workflow_event_sql, 2,
            (const char *const[]){lease->workflow_id, lease->job_id}, error)) goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

static bool manual_download_fail(vr_db_pool *database,
                                 const vr_download_job_lease *lease,
                                 const char *message, vr_error *error) {
    static const char lock_sql[] =
        "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))";
    static const char task_lock_sql[] =
        "SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND status<>'canceled'::task_status FOR UPDATE";
    static const char workflow_lock_sql[] =
        "SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND state='running' AND current_stage='download' FOR UPDATE";
    static const char job_lock_sql[] =
        "SELECT state,lease_token::text,COALESCE(lease_until>clock_timestamp(),false)"
        " FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid"
        " FOR UPDATE";
    static const char job_update_sql[] =
        "UPDATE vr2_jobs SET state='failed',last_error=left($1::text,2000),"
        " lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$2::uuid AND state='running' AND lease_token=$3::uuid"
        " AND lease_until>clock_timestamp()";
    static const char workflow_update_sql[] =
        "UPDATE vr2_workflows SET state='failed',last_error=left($1::text,2000),updated_at=now()"
        " WHERE id=$2::uuid AND state='running' AND current_stage='download'";
    static const char task_update_sql[] =
        "UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',"
        " error_message=left($1::text,1000),updated_at=now() WHERE id=$2::uuid"
        " AND status NOT IN ('published'::task_status,'canceled'::task_status)";
    static const char event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.failed_attempt',"
        " jsonb_build_object('stage','download','attempts',attempts,'state','failed',"
        " 'auto_paused',false,'error',left($2::text,800)) FROM vr2_jobs WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    bool okay = false;
    if (database == NULL || lease == NULL || message == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid download failure evidence");
        return false;
    }
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, lock_sql, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, task_lock_sql, 1,
            (const char *const[]){lease->task_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "stale download failure ignored");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, workflow_lock_sql, 2,
            (const char *const[]){lease->workflow_id, lease->task_id},
            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "stale download failure ignored");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, job_lock_sql, 3,
            (const char *const[]){lease->job_id, lease->workflow_id, lease->task_id},
            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_value(result, 0U, 0U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 0U, NULL), "running") != 0 ||
        vr_db_result_value(result, 0U, 1U, NULL) == NULL ||
        strcmp(vr_db_result_value(result, 0U, 1U, NULL), lease->lease_token) != 0 ||
        vr_db_result_value(result, 0U, 2U, NULL) == NULL ||
        (strcmp(vr_db_result_value(result, 0U, 2U, NULL), "t") != 0 &&
         strcmp(vr_db_result_value(result, 0U, 2U, NULL), "true") != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "stale download failure ignored");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!transaction_changed_one(transaction, job_update_sql, 3,
            (const char *const[]){message, lease->job_id, lease->lease_token}, error) ||
        !transaction_changed_one(transaction, workflow_update_sql, 2,
            (const char *const[]){message, lease->workflow_id}, error) ||
        !transaction_changed_one(transaction, task_update_sql, 2,
            (const char *const[]){message, lease->task_id}, error) ||
        !transaction_changed_one(transaction, event_sql, 2,
            (const char *const[]){lease->job_id, message}, error)) goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

static bool recover_missing_source(vr_db_pool *database, const char *storage_root,
                                   const char *task_id, bool *queued, vr_error *error) {
    vr_db_transaction *transaction = NULL;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    if (!vr_download_recover_missing(transaction, storage_root, task_id, queued, error)) {
        vr_db_transaction_rollback(transaction);
        return false;
    }
    if (!*queued) {
        vr_db_transaction_rollback(transaction);
        return true;
    }
    return vr_db_transaction_commit(transaction, error);
}

int vr_task_youtube_download_json(vr_db_pool *database,
                                  const vr_config *config,
                                  const char *task_id,
                                  char **json,
                                  vr_error *error) {
    static const char task_sql[] =
        "SELECT source_type::text,source_url,upper(status::text),COALESCE(runtime_owner,''),"
        " CASE WHEN " VR_YT_UTC_INVALID("created_at") " OR " VR_YT_UTC_INVALID("updated_at")
        " THEN 'invalid' ELSE 'ok' END FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v WHERE v.task_id=t.id))";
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
                              "V2 task not found", json, error);
        goto done;
    }
    const char *task_time = vr_db_result_value(row, 0U, 4U, NULL);
    if (!task_time || strcmp(task_time,"ok")) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube task timestamps cannot decode as Chrono UTC");goto done;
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
    if (asset_result == -2) {
        status=direct_error(database,503,"","YouTube asset timestamp exceeds qualified conversion bounds",json,error);goto done;
    }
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
            if (error->code==VR_ERROR_INVALID_ARGUMENT) {
                char detail[sizeof(error->message)];memcpy(detail,error->message,sizeof(detail));
                detail[sizeof(detail)-1U]='\0';
                status=direct_error(database,400,"invalid input: ",detail,json,error);
            } else status=500;
            goto done;
        }
        if (present > 0) {
            status = vr_task_youtube_metadata_fetch(database, config, task_id,
                                                    &metadata, error);
            if (status == 503) {
                status=direct_error(database,503,"","YouTube metadata asset timestamp exceeds qualified conversion bounds",json,error);goto done;
            }
            if (status != 200 || metadata == NULL) {
                char detail[sizeof(error->message)];memcpy(detail,error->message,sizeof(detail));
                detail[sizeof(detail)-1U]='\0';
                /* AppError's stable public envelope, not internal transport text. */
                if (status==400) status=direct_error(database,400,"invalid input: ",detail,json,error);
                else if (status==404) status=direct_error(database,404,"resource not found: ",detail,json,error);
                else if (status==502) status=direct_error(database,502,"","upstream temporarily unavailable",json,error);
                else status=500;
                goto done;
            }
            status=500; /* subsequent receipt qualification must succeed */
            asset_result = latest_asset_json(database, task_id, "cover_image",
                                             &cover_asset, error);
            if (asset_result == -2) {
                status=direct_error(database,503,"","YouTube asset timestamp exceeds qualified conversion bounds",json,error);goto done;
            }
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
                    if (error->code==VR_ERROR_INVALID_ARGUMENT) {
                        char detail[sizeof(error->message)];memcpy(detail,error->message,sizeof(detail));
                        detail[sizeof(detail)-1U]='\0';
                        status=direct_error(database,400,"invalid input: ",detail,json,error);
                    } else status=500;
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
            bool queued = false;
            if (succeeded && !recover_missing_source(database, config->storage_root,
                                                     task_id, &queued, error)) {
                if (error->code==VR_ERROR_INVALID_ARGUMENT) {
                    char detail[sizeof(error->message)];memcpy(detail,error->message,sizeof(detail));
                    detail[sizeof(detail)-1U]='\0';
                    status=direct_error(database,400,"invalid input: ",detail,json,error);
                } else status=500;
                goto done;
            }
            status = direct_download_conflict(database,
                queued ? "YOUTUBE_DOWNLOAD_IN_PROGRESS" : "YOUTUBE_DOWNLOAD_RESULT_RECOVERING",
                queued ? "verified missing source recovery queued; poll download progress"
                    : succeeded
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
    char workflow_id[37];
    char job_id[37];
    if (!manual_download_start(database, task_id, source_url,
                               workflow_id, job_id, error)) {
        if (error->code == VR_ERROR_CONFLICT) {
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_IN_PROGRESS", error->message, json, error);
        } else {
            status = direct_error(database, 500, "", "internal server error",
                                  json, error);
        }
        goto done;
    }
    vr_download_job_lease lease;
    bool claimed = false;
    unsigned int lease_seconds = config->job_lease_seconds;
    if (lease_seconds < 30U) lease_seconds = 30U;
    if (lease_seconds > 3600U) lease_seconds = 3600U;
    if (!vr_download_claim_manual(database, task_id, workflow_id, lease_seconds,
                                  &lease, &claimed, error)) {
        status = direct_error(database, 500, "", "internal server error", json, error);
        goto done;
    }
    if (!claimed) {
        status = direct_download_conflict(database,
            "YOUTUBE_DOWNLOAD_IN_PROGRESS",
            "download admission is paused or concurrency is full", json, error);
        goto done;
    }
    (void)job_id;
    char directory_key[128];
    int directory_length = snprintf(directory_key, sizeof(directory_key),
                                    "v2/raw/%s/%s", task_id, workflow_id);
    if (directory_length < 0 || (size_t)directory_length >= sizeof(directory_key)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "download storage path is too long");
        status = direct_error(database, 502, "youtube download failed: ",
                              error->message, json, error);
        goto done;
    }
    char *download_key = NULL;
    uint64_t download_size = 0U;
    int64_t duration_ms = 0;
    if (!vr_youtube_download_run(database, config, &lease, source_url,
            directory_key, &download_key, &download_size, &duration_ms, error)) {
        char failure_message[sizeof(error->message)];
        (void)snprintf(failure_message, sizeof(failure_message), "%s",
                       error->message[0] == '\0' ? "download did not complete" : error->message);
        if (!manual_download_fail(database, &lease, failure_message, error) &&
            error->code == VR_ERROR_CONFLICT) {
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_IN_PROGRESS", error->message, json, error);
        } else {
            status = direct_error(database, 502, "youtube download failed: ",
                                  failure_message, json, error);
        }
        free(download_key);
        goto done;
    }
    char download_sha[65];
    uint64_t actual_size = 0U;
    if (!vr_storage_file_sha256(config->storage_root, download_key,
                                download_sha, &actual_size, error) ||
        actual_size != download_size) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_CONFLICT, "downloaded file size changed");
        char failure_message[sizeof(error->message)];
        (void)snprintf(failure_message, sizeof(failure_message), "%s", error->message);
        if (!manual_download_fail(database, &lease, failure_message, error) &&
            error->code == VR_ERROR_CONFLICT) {
            status = direct_download_conflict(database,
                "YOUTUBE_DOWNLOAD_IN_PROGRESS", error->message, json, error);
        } else {
            status = direct_error(database, 502, "youtube download failed: ",
                                  failure_message, json, error);
        }
        free(download_key);
        goto done;
    }
    vr_download_progress completed_progress = {0};
    completed_progress.downloaded_bytes = (int64_t)actual_size;
    completed_progress.total_bytes = (int64_t)actual_size;
    completed_progress.has_total_bytes = true;
    completed_progress.percent = 99;
    bool progress_recorded = false;
    bool lease_held = false;
    if (!vr_download_progress_record(database, lease.job_id, lease.lease_token,
            &completed_progress, &progress_recorded, error)) {
        status = direct_error(database, 500, "", "internal server error", json, error);
        free(download_key);
        goto done;
    }
    if (!progress_recorded) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "download lease lost while recording completion progress");
        status = direct_download_conflict(database,
            "YOUTUBE_DOWNLOAD_IN_PROGRESS", error->message, json, error);
        free(download_key);
        goto done;
    }
    bool heartbeat_ok = vr_download_lease_heartbeat(database, lease.job_id,
        lease.lease_token, lease_seconds, &lease_held, error);
    if (!heartbeat_ok) {
        status = direct_error(database, 500, "", "internal server error", json, error);
        free(download_key);
        goto done;
    }
    if (!lease_held) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost before settlement");
        status = direct_download_conflict(database,
            "YOUTUBE_DOWNLOAD_IN_PROGRESS", error->message, json, error);
        free(download_key);
        goto done;
    }
    if (!manual_download_settle(database, &lease, download_key, download_sha,
                                actual_size, duration_ms, error)) {
        char failure_message[sizeof(error->message)];
        (void)snprintf(failure_message, sizeof(failure_message), "%s", error->message);
        if (error->code != VR_ERROR_CONFLICT)
            (void)manual_download_fail(database, &lease, failure_message, error);
        status = error->code == VR_ERROR_CONFLICT
            ? direct_download_conflict(database, "YOUTUBE_DOWNLOAD_IN_PROGRESS",
                                       failure_message, json, error)
            : direct_error(database, 502, "youtube download failed: ",
                           failure_message, json, error);
        free(download_key);
        goto done;
    }
    free(download_key);
    status = vr_task_youtube_download_json(database, config, task_id, json, error);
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

/* Rust valid_media checks metadata, not a readable regular-file descriptor.
 * Walk pinned directory descriptors, no symlink following, and inspect the
 * leaf without opening its contents (a directory, FIFO or empty file is false). */
static int enqueue_media(const char *root,const char *key,vr_error *error){
    bool exists=false,regular=false,nonempty=false;
    if (!vr_storage_probe_leaf(root,key,&exists,&regular,&nonempty,error)) return -1;
    return nonempty?1:0;
}
static bool enqueue_command(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_error *error){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,args,&r,error);vr_db_result_free(r);return ok;
}
static int enqueue_workflow_receipt(vr_db_pool *db,const char *workflow,vr_error *error){
    vr_db_result *r=NULL;int status=500;
    static const char read_flow[]="SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
       " OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN false ELSE true END"
       " FROM vr2_workflows WHERE id=$1::uuid";
    if(!vr_db_query_params(db,read_flow,1,&workflow,&r,error))goto done;
    if(vr_db_result_rows(r)==0U){vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow %s",workflow);status=404;goto done;}
    const char *v=vr_db_result_value(r,0U,0U,NULL);
    if(!v||strcmp(v,"t"))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_query_params(db,"SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='download')",1,&workflow,&r,error))goto done;
    v=vr_db_result_value(r,0U,0U,NULL);
    if(v&&!strcmp(v,"t"))status=200;
    else if(v&&!strcmp(v,"f")){vr_error_set(error,VR_ERROR_UNAVAILABLE,"download stage was not persisted");status=502;}
done:
    vr_db_result_free(r);if(status==500)vr_error_set(error,VR_ERROR_INTERNAL,"internal server error");return status;
}

int vr_task_youtube_download_enqueue_json(vr_db_pool *database,
                                          const char *storage_root,
                                          const char *task_id,
                                          char **json,
                                          vr_error *error) {
    /* read_task's V1Task eagerly decodes both timestamps before any
     * eligibility decision. SQLx binary chrono decode cannot represent
     * PostgreSQL infinity or UTC years beyond 262142; PostgreSQL's
     * earliest finite year is within Chrono MIN_UTC. This route never
     * serializes these timestamps, so no RFC3339 formatting limit. */
    static const char task_sql[] =
        "SELECT source_type::text,upper(status::text),runtime_owner,"
        " CASE WHEN created_at IS NULL OR updated_at IS NULL"
        " OR NOT isfinite(created_at) OR NOT isfinite(updated_at) THEN 'invalid'"
        " WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142"
        " OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END"
        " FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v WHERE v.task_id=t.id)) FOR UPDATE";
    static const char legacy_sql[] =
        "SELECT status FROM operation_inbox WHERE operation_key=$1::text LIMIT 1";
    static const char latest_job_sql[] =
        "SELECT j.state FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.stage='download'"
        " ORDER BY w.generation DESC,j.created_at DESC LIMIT 1";
    static const char latest_asset_sql[] =
        "SELECT storage_key,"
        " CASE WHEN created_at IS NULL OR NOT isfinite(created_at) THEN 'invalid'"
        " WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142 THEN 'invalid'"
        " ELSE 'ok' END FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char latest_workflow_sql[] =
        "SELECT state,current_stage,NOT EXISTS(SELECT 1 FROM jsonb_each($2::jsonb) x"
        " WHERE configuration->x.key IS DISTINCT FROM x.value),id::text"
        " FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char overrides[] =
        "{\"manual_download_only\":true,\"manual_download_enqueued\":true,"
        "\"legacy_auto_runtime_profile\":false,\"auto_publish\":false,"
        "\"auto_publish_platforms\":[],\"auto_dub_p2\":false}";
    static const char insert_workflow_sql[] =
        "WITH previous AS (SELECT generation,configuration FROM vr2_workflows"
        " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM previous),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM previous),'{}'::jsonb) AS configuration)"
        " INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','download',"
        " CASE WHEN jsonb_typeof(configuration)='object' THEN"
        " (configuration-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'p1_first','parallel_echo','parallel_youdub','post_publish_p2',"
        " 'post_publish_auto_append']::text[])||$2::jsonb ELSE configuration END FROM base"
        " RETURNING id::text,generation::text";
    static const char insert_job_sql[] =
        "INSERT INTO operation_inbox(id,operation_key,request_json,workflow_id,task_id,stage,generation,max_attempts,runtime_engine)"
        " VALUES(gen_random_uuid(),'vr2:'||$1::uuid::text||':download:'||$3::integer::text,'{}'::jsonb,"
        " $1::uuid,$2::uuid,'download',$3::integer,4,'rust-v2') ON CONFLICT(operation_key) DO NOTHING";
    static const char clear_task_sql[] =
        "UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid";
    static const char restart_event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,NULL,"
        " 'workflow.restarted_from_stage',jsonb_build_object('generation',$2::integer,'stage','download'))";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    int status = 500;
    const char *value;
    char operation_key[64], workflow_id[37]={0}, generation[16]={0};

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
        vr_db_result_columns(result) != 4U || vr_db_result_rows(result) > 1U) {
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
    const char *timestamp_guard = vr_db_result_value(result, 0U, 3U, NULL);
    if (!timestamp_guard || strcmp(timestamp_guard, "ok") != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download task timestamps cannot decode as Chrono UTC");goto done;
    }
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
            if (vr_db_result_rows(result) == 1U) {
                const char *asset_guard = vr_db_result_value(result, 0U, 1U, NULL);
                if (!asset_guard || strcmp(asset_guard, "ok") != 0) {
                    vr_error_set(error, VR_ERROR_INTERNAL,
                                 "YouTube latest raw asset timestamp cannot decode as Chrono UTC");goto done;
                }
            }
            bool has_raw_key = raw_key != NULL;
            char *raw_copy = raw_key == NULL ? NULL : strdup(raw_key);
            vr_db_result_free(result);
            result = NULL;
            if (has_raw_key && raw_copy == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to copy raw video key");
                goto done;
            }
            int media = raw_copy == NULL ? 0 : enqueue_media(storage_root, raw_copy, error);
            free(raw_copy);
            if (media < 0) {
                if(error->code==VR_ERROR_INVALID_ARGUMENT) {
                    const char *why=strcmp(error->message,"symbolic link in storage path")==0?"symbolic link in storage path":"invalid storage key";
                    if(!plain_error(transaction,"invalid input: ",why,json,error)) goto done;
                    status=400;
                }
                goto done;
            }
            if (media == 1) {
                if (!task_status_json(transaction, task_id, "completed", json, error)) goto done;
                status = 200;
                goto done;
            }
            bool queued = false;
            if (!vr_download_recover_missing(transaction, storage_root, task_id, &queued, error))
                goto done;
            if (queued) {
                if (!task_status_json(transaction, task_id, "queued", json, error)) goto done;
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
    if (!vr_db_transaction_query(transaction, latest_workflow_sql, 2,
            (const char *const[]){task_id, overrides}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 4U) {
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
            stage != NULL && strcmp(stage, "download") == 0) {
            if(matches==NULL)goto done;
            if(strcmp(matches,"t")!=0) {
                vr_db_result_free(result);result=NULL;
                if(!plain_error(transaction,"conflict: ","same stage already running with different settings; cannot mutate an active generation",json,error))goto done;
                status=409;goto done;
            }
            const char *id=vr_db_result_value(result,0U,3U,NULL);
            if(!id||strlen(id)!=36U)goto done;
            memcpy(workflow_id,id,37U);
            vr_db_result_free(result);result=NULL;
            if(!task_status_json(transaction,task_id,"queued",json,error))goto done;
            status=200;goto done;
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
    if (!vr_db_transaction_query(transaction, insert_workflow_sql, 2,
            (const char *const[]){task_id, overrides}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result)!=1U || vr_db_result_columns(result)!=2U) goto done;
    const char *id=vr_db_result_value(result,0U,0U,NULL),*gen=vr_db_result_value(result,0U,1U,NULL);
    if(!id||strlen(id)!=36U||!gen||strlen(gen)>=sizeof(generation))goto done;
    memcpy(workflow_id,id,37U);memcpy(generation,gen,strlen(gen)+1U);
    vr_db_result_free(result);result=NULL;
    if(!enqueue_command(transaction,insert_job_sql,3,(const char *const[]){workflow_id,task_id,generation},error)||
       !enqueue_command(transaction,clear_task_sql,1,(const char *const[]){task_id},error)||
       !enqueue_command(transaction,restart_event_sql,2,(const char *const[]){workflow_id,generation},error)||
       !task_status_json(transaction,task_id,"queued",json,error))goto done;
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
            transaction=NULL;
            /* Rust commits restart_at before reading WorkflowInfo and then checks the
             * actual persisted download job. A suppressed INSERT is a 502, not a
             * rollback of a generation the scheduler already committed. */
            if(workflow_id[0]) {
                const int post=enqueue_workflow_receipt(database,workflow_id,error);
                if(post!=200){
                    free(*json);*json=NULL;
                    if(post==404){
                        char detail[100];
                        snprintf(detail,sizeof(detail),"{\"detail\":\"resource not found: workflow %s\"}",workflow_id);
                        *json=strdup(detail);
                        if(!*json)return 500;
                    }
                    return post;
                }
            }
        } else {
            vr_db_transaction_rollback(transaction);
        }
    }
    if (status >= 500 && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube download enqueue failed");
    return status;
}
