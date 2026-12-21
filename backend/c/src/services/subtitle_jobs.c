#include "videoroll/subtitle_jobs.h"

#include "subtitle_request.h"
#include "videoroll/storage.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool reply(const vr_db_result *row, size_t column, char **json, vr_error *error) {
    size_t length;
    const char *value = vr_db_result_value(row, 0U, column, &length);
    if (value == NULL || (*json = malloc(length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "subtitle result is unavailable");
        return false;
    }
    memcpy(*json, value, length + 1U);
    return true;
}

static bool verify_original(vr_db_transaction *tx, const char *root,
                            const vr_subtitle_request *request, vr_error *error) {
    static const char asset_sql[] =
        "SELECT a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id"
        " WHERE a.task_id=$1::uuid AND a.kind='video_raw' AND a.storage_key=$2"
        " AND t.runtime_owner='rust' ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a";
    static const char ledger_sql[] =
        "SELECT state='live' AND checksum_sha256=$2 AND size_bytes=$3::bigint"
        " FROM storage_objects WHERE storage_key=$1 FOR UPDATE";
    vr_db_result *row = NULL;
    uint64_t size;
    char sha[65], bytes[32];
    bool okay = false;
    if (strncmp(request->raw_key, "v2/", 3U) == 0) return true;
    if (!vr_db_transaction_query(tx, asset_sql, 2,
            (const char *const[]){request->task_id, request->raw_key}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "original asset does not belong to Rust task");
        goto done;
    }
    if (!vr_storage_file_sha256(root, request->raw_key, sha, &size, error)) {
        if (error->code == VR_ERROR_NOT_FOUND)
            vr_error_set(error, VR_ERROR_INTERNAL, "original asset file is unavailable");
        else if (strcmp(error->message, "storage file is not regular") == 0)
            vr_error_set(error, VR_ERROR_CONFLICT, "original asset is not a regular file");
        goto done;
    }
    (void)snprintf(bytes, sizeof(bytes), "%" PRIu64, size);
    const char *saved_sha = vr_db_result_value(row, 0U, 0U, NULL);
    const char *saved_size = vr_db_result_value(row, 0U, 1U, NULL);
    if (size == 0U || (saved_sha != NULL && *saved_sha != '\0' && strcasecmp(saved_sha, sha) != 0) ||
        (saved_size != NULL && strcmp(saved_size, bytes) != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "original asset checksum or size mismatch");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(tx, ledger_sql, 3,
            (const char *const[]){request->raw_key, sha, bytes}, &row, error)) goto done;
    const char *matches = vr_db_result_value(row, 0U, 0U, NULL);
    okay = vr_db_result_rows(row) == 0U || (matches != NULL && strcmp(matches, "t") == 0);
    if (!okay) vr_error_set(error, VR_ERROR_CONFLICT, "original asset registry identity mismatch");
done:
    vr_db_result_free(row);
    return okay;
}

static int error_status(const vr_error *error) {
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

static bool selective_indices_are_integers(const vr_json_document *document,
                                           vr_json_value values, vr_error *error) {
    if (!vr_json_value_is_array(document, values)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "selective indices must be integers");
        return false;
    }
    size_t count = vr_json_value_size(document, values);
    for (size_t i = 0U; i < count; ++i) {
        int64_t index;
        if (!vr_json_value_i64(document, vr_json_array_get_value(document, values, i), &index)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "selective indices must be integers");
            return false;
        }
    }
    return true;
}

static int subtitle_job_create(vr_db_pool *database, const char *root, const char *body,
                               size_t length, bool selective_action,
                               char **response, vr_error *error) {
    static const char task_sql[] =
        "SELECT lower(t.status::text),t.runtime_owner,"
        " COALESCE(lower(trim(origin_kind)) IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false)"
        " OR COALESCE(lower(trim(split_part(created_by,';',1)))"
        " IN ('auto_youtube','youtube_home_scan','youtube_task_restart'),false)"
        " FROM tasks t WHERE t.id=$1::uuid AND (runtime_owner='rust' OR"
        " EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)) FOR UPDATE OF t";
    static const char legacy_sql[] =
        "SELECT jsonb_build_object('job_id',id,'status',status::text)::text"
        " FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running')"
        " ORDER BY created_at,id LIMIT 1";
    static const char raw_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid AND kind='video_raw'"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char has_raw_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)";
    static const char guard_sql[] =
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt')"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=$1::uuid AND j.stage='subtitle' AND j.state IN ('pending','running','awaiting')"
        " AND w.state='running' AND w.current_stage='subtitle'),"
        " EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND ("
        " (stage='publish' AND (state IN ('pending','running','awaiting','unknown')"
        " OR (state='succeeded' AND COALESCE(result->>'skipped','')='')))"
        " OR (stage='sau_publish' AND state IN ('queued','dispatching','accepted','submitted','published','unknown'))))"
        " OR (EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid AND runtime_engine='rust-task-cutover'"
        " AND status='completed') AND EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid))"
        " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
        " (state::text IN ('draft','submitting','submitted','published','unknown')"
        " OR NULLIF(external_id,'') IS NOT NULL OR NULLIF(external_url,'') IS NOT NULL"
        " OR NULLIF(bvid,'') IS NOT NULL OR NULLIF(aid,'') IS NOT NULL))";
    static const char configuration_sql[] =
        "SELECT (jsonb_build_object('standalone_subtitle_runtime_profile',$1::boolean,"
        " 'subtitle',CASE WHEN NOT $1::boolean THEN $3::jsonb WHEN $2::boolean THEN '{\"resume\":true}'::jsonb"
        " ELSE '{}'::jsonb END,'render',CASE WHEN $1::boolean THEN '{}'::jsonb ELSE $4::jsonb END)"
        " || CASE WHEN NOT $1::boolean THEN"
        " '{\"auto_publish\":false,\"auto_publish_platforms\":[],\"auto_dub_p2\":false}'::jsonb ELSE '{}'::jsonb END"
        " || CASE WHEN $5::jsonb IS NOT NULL THEN jsonb_build_object('subtitle_resume_plan',$5::jsonb)"
        " ELSE '{}'::jsonb END)::text";
    static const char latest_sql[] =
        "SELECT w.id::text,w.state,w.current_stage,NOT EXISTS(SELECT 1 FROM jsonb_each($2::jsonb) AS c(k,v)"
        " WHERE CASE WHEN c.k IN ('subtitle','render') THEN EXISTS(SELECT 1 FROM jsonb_each(c.v) AS p(k,v)"
        " WHERE (w.configuration->c.k->p.k) IS DISTINCT FROM p.v)"
        " ELSE (w.configuration->c.k) IS DISTINCT FROM c.v END)"
        " FROM vr2_workflows w WHERE w.task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE OF w";
    static const char existing_job_sql[] =
        "SELECT state,jsonb_build_object('job_id',id,'status',CASE WHEN state IN ('pending','awaiting')"
        " THEN 'queued' ELSE state END)::text FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='subtitle'"
        " ORDER BY created_at DESC LIMIT 1";
    static const char insert_sql[] =
        "WITH previous AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM previous),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM previous),'{}'::jsonb) AS config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','subtitle',"
        " ((config-(CASE WHEN $3::boolean THEN ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','legacy_auto_runtime_profile','selective_retranslate',"
        " 'subtitle_resume_plan','auto_publish','auto_publish_platforms','auto_dub_p2','dubbing','publish',"
        " 'auto_publish_dubbing_job_id','p1_first','parallel_echo','parallel_youdub','post_publish_p2',"
        " 'post_publish_auto_append']::text[] ELSE ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','legacy_auto_runtime_profile','subtitle','render',"
        " 'selective_retranslate','subtitle_resume_plan','auto_publish','auto_publish_platforms','auto_dub_p2',"
        " 'dubbing','publish','auto_publish_dubbing_job_id','p1_first','parallel_echo','parallel_youdub',"
        " 'post_publish_p2','post_publish_auto_append']::text[] END))||CASE WHEN $3::boolean THEN"
        " (($2::jsonb-'subtitle')||jsonb_build_object('subtitle',"
        " COALESCE(config->'subtitle','{}'::jsonb)||COALESCE(($2::jsonb)->'subtitle','{}'::jsonb)))"
        " ELSE $2::jsonb END) FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine) SELECT gen_random_uuid(),id,$1::uuid,'subtitle',"
        " generation,'vr2:'||id::text||':subtitle:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow RETURNING id),"
        " task AS (UPDATE tasks SET status='downloaded',error_code=NULL,error_message=NULL,updated_at=now()"
        " WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        " jsonb_build_object('generation',generation,'stage','subtitle') FROM workflow)"
        " SELECT jsonb_build_object('job_id',id,'status','queued')::text FROM job";

    vr_subtitle_request request = {0};
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL, *config = NULL;
    char *plan = NULL, *selective_overrides = NULL;
    char flow_id[37];
    int code = 500;
    *response = NULL;
    if (!vr_subtitle_read_request(body, length, &request, error)) goto done;
    const char *const task[] = {request.task_id};
    if (!vr_db_transaction_begin(database, &tx, error) ||
        !vr_db_transaction_query(tx, task_sql, 1, task, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        goto done;
    }
    const char *status = vr_db_result_value(row, 0U, 0U, NULL);
    if (strcmp(status, "published") == 0 || strcmp(status, "canceled") == 0 || strcmp(status, "publishing") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "task is stopped or already publishing/published");
        goto done;
    }
    const char *owner = vr_db_result_value(row, 0U, 1U, NULL);
    bool rust_owned = owner != NULL && strcmp(owner, "rust") == 0;
    if (!request.explicit_profile)
        request.automatic = strcmp(vr_db_result_value(row, 0U, 2U, NULL), "t") == 0;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(tx, legacy_sql, 1, task, &row, error)) goto done;
    if (vr_db_result_rows(row) == 1U && !selective_action) {
        if (reply(row, 0U, response, error)) code = 200;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!selective_action) {
        if (!vr_db_transaction_query(tx, raw_sql, 1, task, &row, error)) goto done;
        const char *latest = vr_db_result_value(row, 0U, 0U, NULL);
        if (latest == NULL || strcmp(latest, request.raw_key) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "requested input.key is not the task's current raw video asset");
            goto done;
        }
        vr_db_result_free(row);
        row = NULL;
        if (!verify_original(tx, root, &request, error)) goto done;
    }
    if (request.selective &&
        !selective_indices_are_integers(request.document, request.selective_indices, error)) goto done;
    if (request.explicit_publish) {
        code = 501;
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "explicit after_render publishing is not migrated to C");
        goto done;
    }
    if (request.selective &&
        !vr_subtitle_retranslate_prepare(tx, root, &request, &selective_overrides, error)) goto done;
    if (request.after_render && !request.automatic) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "after_render runtime profile requires automatic subtitle execution");
        goto done;
    }
    if ((!request.selective && !vr_subtitle_resume_prepare(tx, root, &request, &plan, error)) ||
        !vr_db_transaction_query(tx, guard_sql, 1, task, &row, error)) goto done;
    if (!request.selective && plan == NULL &&
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "existing subtitles cannot be silently reused as a new V1 subtitle job");
        goto done;
    }
    if (!rust_owned) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2-owned task not found");
        goto done;
    }
    if (strcmp(vr_db_result_value(row, 0U, 1U, NULL), "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "a queued, successful or uncertain publication blocks restart; verify external outcome first");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    const char *overrides = NULL;
    if (request.selective) {
        overrides = selective_overrides;
    } else {
        if (!vr_db_transaction_query(tx, configuration_sql, 5, (const char *const[]){
                request.automatic ? "true" : "false", request.resume ? "true" : "false",
                request.subtitle, request.render, plan}, &config, error)) goto done;
        overrides = vr_db_result_value(config, 0U, 0U, NULL);
        if (overrides == NULL) goto done;
    }
    size_t config_length = strlen(overrides);
    if (config_length > VR_SUBTITLE_OVERRIDES_LIMIT) {
        vr_json_document *document = NULL;
        char *compact = NULL;
        size_t compact_length = 0U;
        bool serialized = vr_json_parse(overrides, config_length, 4U * 1024U * 1024U, &document, error) &&
                          vr_json_write(document, &compact, &compact_length, error);
        vr_json_document_free(document);
        free(compact);
        if (!serialized) goto done;
        if (compact_length > VR_SUBTITLE_OVERRIDES_LIMIT) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "workflow overrides exceed 64KB");
            goto done;
        }
    }
    const char *parameters[] = {request.task_id, overrides};
    if (!vr_db_transaction_query(tx, latest_sql, 2, parameters, &row, error)) goto done;
    bool existing = false;
    if (vr_db_result_rows(row) == 1U) {
        const char *state = vr_db_result_value(row, 0U, 1U, NULL);
        const char *stage = vr_db_result_value(row, 0U, 2U, NULL);
        if (strcmp(state, "unknown") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "uncertain external workflow must be reconciled first");
            goto done;
        }
        if (strcmp(state, "running") == 0 && stage != NULL && strcmp(stage, "subtitle") == 0) {
            if (strcmp(vr_db_result_value(row, 0U, 3U, NULL), "t") != 0) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "same stage already running with different settings; cannot mutate an active generation");
                goto done;
            }
            memcpy(flow_id, vr_db_result_value(row, 0U, 0U, NULL), sizeof(flow_id));
            existing = true;
        } else if (strcmp(state, "running") == 0 || strcmp(state, "paused") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another workflow is active or paused; stop or resume it before restarting");
            goto done;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (existing) {
        if (!vr_db_transaction_query(tx, existing_job_sql, 1, (const char *const[]){flow_id}, &row, error)) goto done;
        const char *state = vr_db_result_value(row, 0U, 0U, NULL);
        if (state == NULL) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "native subtitle stage not durably queued");
            goto done;
        }
        if (strcmp(state, "pending") != 0 && strcmp(state, "awaiting") != 0 &&
            strcmp(state, "running") != 0 && strcmp(state, "succeeded") != 0 && strcmp(state, "failed") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "%s", strcmp(state, "unknown") == 0 ?
                         "subtitle result is uncertain; do not reschedule" : "native subtitle stage is not schedulable");
            goto done;
        }
    } else {
        if (selective_action) {
            if (!vr_db_transaction_query(tx, has_raw_sql, 1, task, &row, error)) goto done;
            if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "stage subtitle requires an existing V2 video_raw asset");
                goto done;
            }
            vr_db_result_free(row);
            row = NULL;
        }
        if (!vr_db_transaction_query(tx, insert_sql, 3,
                (const char *const[]){request.task_id, overrides,
                                      request.selective ? "true" : "false"}, &row, error)) goto done;
    }
    if (!reply(row, existing ? 1U : 0U, response, error)) goto done;
    bool committed = vr_db_transaction_commit(tx, error);
    tx = NULL;
    if (committed) code = 200;
done:
    vr_db_result_free(row);
    vr_db_result_free(config);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    free(plan);
    free(selective_overrides);
    vr_subtitle_request_free(&request);
    if (code != 200) {
        free(*response);
        *response = NULL;
        if (code == 500) code = error_status(error);
    }
    return code;
}

int vr_subtitle_job_create(vr_db_pool *database, const char *root, const char *body,
                           size_t length, char **response, vr_error *error) {
    return subtitle_job_create(database, root, body, length, false, response, error);
}

int vr_subtitle_retranslate_action(vr_db_pool *database, const char *root,
                                   const char *task_id, const char *body,
                                   size_t length, char **response, vr_error *error) {
    static const char request_sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'runtime_profile',false,"
        "'input',jsonb_build_object('type','storage','key','v2/raw/'||$1::text||'/selective-action.mp4'),"
        "'selective_retranslate',jsonb_build_object('indices',$2::jsonb))::text";
    vr_json_document *document = NULL;
    vr_db_result *row = NULL;
    char *indices = NULL, *request_body = NULL;
    int status = 500;
    *response = NULL;
    if (!vr_json_parse(body, length, 2U * 1024U * 1024U, &document, error)) return 400;
    vr_json_value root_value = vr_json_root_value(document);
    vr_json_value values = vr_json_object_get_value(document, root_value, "indices");
    if (!vr_json_value_is_object(document, root_value) || !vr_json_value_is_array(document, values)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "indices must contain 1..5000 entries");
        status = 400;
        goto done;
    }
    if (!selective_indices_are_integers(document, values, error)) {
        status = 400;
        goto done;
    }
    size_t index_length = 0U;
    if (!vr_json_value_write(document, values, 1024U * 1024U,
                             &indices, &index_length, error)) {
        status = 400;
        goto done;
    }
    (void)index_length;
    if (!vr_db_query_params(database, request_sql, 2,
            (const char *const[]){task_id, indices}, &row, error)) goto done;
    size_t request_length;
    const char *serialized = vr_db_result_value(row, 0U, 0U, &request_length);
    request_body = malloc(request_length + 1U);
    if (serialized == NULL || request_body == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize selective subtitle request");
        goto done;
    }
    memcpy(request_body, serialized, request_length + 1U);
    status = subtitle_job_create(database, root, request_body, request_length, true,
                                 response, error);
done:
    vr_db_result_free(row);
    vr_json_document_free(document);
    free(indices);
    free(request_body);
    return status;
}

/* chrono emits UTC with no fraction for whole seconds, otherwise 3 or 6 digits. */
#define UTC_TIMESTAMP(column) \
    " to_char(" column " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " column ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " column ")::bigint%1000=0 THEN" \
    " to_char(" column ",'.MS\"Z\"') ELSE to_char(" column ",'.US\"Z\"') END"

int vr_subtitle_job_get(vr_db_pool *database, const char *job_id,
                        char **response, vr_error *error) {
    static const char sql[] =
        "WITH legacy AS (SELECT id,task_id,status::text,progress,logs_key,error_message,created_at,updated_at"
        " FROM subtitle_jobs WHERE id=$1::uuid), picked AS (SELECT * FROM legacy UNION ALL"
        " SELECT id,task_id,CASE WHEN state IN ('pending','awaiting') THEN 'queued'"
        " WHEN state IN ('succeeded','running','failed','canceled') THEN state ELSE 'paused' END,"
        " CASE WHEN state='succeeded' THEN 100 ELSE 0 END,NULL,last_error,created_at,updated_at"
        " FROM vr2_jobs WHERE id=$1::uuid AND stage='subtitle' AND NOT EXISTS(SELECT 1 FROM legacy))"
        " SELECT jsonb_build_object('job_id',p.id,'task_id',p.task_id,'status',p.status,'progress',p.progress,"
        " 'logs_key',p.logs_key,'error_message',p.error_message,'created_at'," UTC_TIMESTAMP("p.created_at")
        ",'updated_at'," UTC_TIMESTAMP("p.updated_at") ","
        " 'artifacts',COALESCE((SELECT jsonb_agg(jsonb_build_object('kind',a.kind::text,'key',a.storage_key)"
        " ORDER BY a.created_at) FROM assets a WHERE a.task_id=p.task_id AND a.kind::text IN"
        " ('audio_wav','segments_json','subtitle_srt','subtitle_ass','video_final','log')),'[]'::jsonb))::text FROM picked p";
    vr_db_result *row = NULL;
    char id[37];
    *response = NULL;
    if (!vr_subtitle_uuid(job_id, strlen(job_id), id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle job UUID");
        return 400;
    }
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){id}, &row, error)) return 500;
    int code = 500;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "subtitle job not found");
        code = 404;
    } else if (reply(row, 0U, response, error)) code = 200;
    vr_db_result_free(row);
    return code;
}
