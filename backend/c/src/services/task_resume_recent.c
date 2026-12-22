#include "videoroll/task_resume_recent.h"

#include "videoroll/task_publish_reconcile.h"
#include "videoroll/subtitle_jobs.h"
#include "videoroll/youtube_sources.h"
#include "videoroll/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_RECENT_RESUME_LIMIT 500U
#define VR_RECENT_RESUME_RESULTS_LIMIT (2U * 1024U * 1024U)

static const char candidate_sql[] =
    "SELECT t.id::text,t.updated_at::text,t.source_type::text,"
    " t.source_url,t.source_license::text,j.id::text,j.stage,j.state,"
    " s.id::text,s.request_json::text,a.storage_key,"
    " EXISTS(SELECT 1 FROM assets x WHERE x.task_id=t.id AND x.kind='subtitle_srt'::asset_kind)::text"
    " FROM tasks t"
    " LEFT JOIN LATERAL (SELECT id,stage,state FROM vr2_jobs"
    "   WHERE task_id=t.id ORDER BY created_at DESC,id DESC LIMIT 1) j ON true"
    " LEFT JOIN LATERAL (SELECT id,request_json FROM subtitle_jobs"
    "   WHERE task_id=t.id ORDER BY created_at DESC,id DESC LIMIT 1) s ON true"
    " LEFT JOIN LATERAL (SELECT storage_key FROM assets"
    "   WHERE task_id=t.id AND kind='video_raw'::asset_kind"
    "   ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
    " WHERE t.runtime_owner='rust' AND t.status='failed'::task_status"
    " AND t.updated_at>=now()-($1::bigint*interval '1 hour')"
    " ORDER BY t.updated_at DESC,t.created_at DESC,t.id DESC LIMIT $2::bigint";

static const char restart_guard_sql[] =
    "SELECT t.runtime_owner='rust' AND t.status='failed'::task_status"
    " AND t.updated_at=$2::timestamptz AND t.source_license::text<>'unknown'"
    " AND t.stopped_status IS NULL AND t.active_publish_batch_id IS NULL"
    " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL"
    " AND (SELECT id FROM vr2_jobs WHERE task_id=t.id"
    "      ORDER BY created_at DESC,id DESC LIMIT 1) IS NOT DISTINCT FROM $3::uuid"
    " AND ($3::uuid IS NULL OR EXISTS(SELECT 1 FROM vr2_jobs j"
    "   WHERE j.id=$3::uuid AND j.task_id=t.id AND j.stage=$4"
    "     AND j.state='failed' AND j.lease_token IS NULL AND j.lease_until IS NULL))"
    " AND ($3::uuid IS NOT NULL OR ("
    "   NOT EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=t.id)"
    "   AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind)"
    "   AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=t.id)"
    "   AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=t.id)"
    "   AND NOT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=t.id AND engine='rust-v2')))"
    " FROM tasks t WHERE t.id=$1::uuid";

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

static const char cleanup_blocked_sql[] =
    "SELECT"
    " EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid"
    "   AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid"
    "   AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND"
    "   (state::text IN ('draft','submitting','unknown') OR"
    "    (state::text='submitted' AND response_json->>'runtime'='rust'"
    "     AND response_json->>'receipt_verified'='false'"
    "     AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs WHERE task_id=$1::uuid AND status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2'"
    "   AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
    " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=$1::uuid AND"
    "   (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')"
    "    OR (status IN ('paused','preview_ready','needs_review') AND updated_at>now()-interval '7 days')))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid"
    "   AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
    "   AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
    "   AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends p"
    "     WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
    "   AND state NOT IN ('submitted','published','failed'))";

static bool query(vr_db_transaction *transaction, const char *sql, int count,
                  const char *const parameters[], vr_db_result **result,
                  vr_error *error) {
    if (!vr_db_transaction_query(transaction, sql, count, parameters, result, error))
        return false;
    if (vr_db_result_type(*result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(*result) != 1U || vr_db_result_columns(*result) == 0U) {
        vr_db_result_free(*result);
        *result = NULL;
        vr_error_set(error, VR_ERROR_INTERNAL, "recent recovery query returned an invalid result");
        return false;
    }
    return true;
}

static bool scalar_bool(vr_db_transaction *transaction, const char *sql, int count,
                        const char *const parameters[], bool *value,
                        vr_error *error) {
    vr_db_result *result = NULL;
    const char *cell;
    bool okay = false;
    if (!query(transaction, sql, count, parameters, &result, error)) return false;
    cell = vr_db_result_value(result, 0U, 0U, NULL);
    if (cell == NULL || (strcmp(cell, "t") != 0 && strcmp(cell, "f") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "recent recovery query returned an invalid boolean");
    } else {
        *value = strcmp(cell, "t") == 0;
        okay = true;
    }
    vr_db_result_free(result);
    return okay;
}

static int restart_new_workflow(vr_db_pool *database, const char *task_id,
                                const char *updated_at, const char *expected_job,
                                const char *stage, const char *configuration,
                                char job_id[37], vr_error *error) {
    static const char latest_workflow_sql[] =
        "SELECT state,current_stage FROM vr2_workflows WHERE task_id=$1::uuid"
        " ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char asset_guard_sql[] =
        "SELECT CASE WHEN $2='download' THEN true ELSE"
        " EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)"
        " AND ($2 NOT IN ('render','dubbing') OR"
        " EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='subtitle_srt'::asset_kind)) END";
    static const char insert_sql[] =
        "WITH previous AS (SELECT generation,configuration FROM vr2_workflows"
        " WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM previous),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM previous),'{}'::jsonb) AS config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running',$2::text,"
        " CASE WHEN $3::jsonb IS NULL THEN"
        "   (config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        "    'after_render_publish','after_render_input','subtitle_resume_plan','p1_first',"
        "    'parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[])"
        " ELSE $3::jsonb END FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,"
        " operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,$2::text,generation,"
        " 'vr2:'||id::text||':'||$2::text||':'||generation::text,'{}'::jsonb,"
        " CASE WHEN $2='download' THEN 4 ELSE 5 END,'rust-v2' FROM workflow RETURNING id),"
        " task AS (UPDATE tasks SET status=CASE $2::text WHEN 'download' THEN 'created'::task_status"
        "   WHEN 'subtitle' THEN 'downloaded'::task_status WHEN 'render' THEN 'subtitle_ready'::task_status"
        "   ELSE 'rendered'::task_status END,error_code=NULL,error_message=NULL,updated_at=now()"
        "   WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        "   SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',"
        "     jsonb_build_object('generation',generation,'stage',$2::text) FROM workflow)"
        " SELECT id::text FROM job";
    static const char guard_lock_sql[] =
        "LOCK TABLE pipeline_runs,operation_inbox,assets,subtitles,subtitle_jobs,"
        "render_jobs,render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events "
        "IN SHARE ROW EXCLUSIVE MODE NOWAIT";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char blockers[2048];
    bool guard = false;
    bool blocked = false;
    bool okay = false;
    int status = 409;

    if (!vr_db_transaction_begin(database, &transaction, error)) return 500;
    if (!query(transaction,
            "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",
            1, (const char *const[]){task_id}, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, guard_lock_sql, 0, NULL, &result, error)) {
        if (error->code == VR_ERROR_LOCK_BUSY)
            vr_error_set(error, VR_ERROR_CONFLICT, "another worker is changing a recovery ledger");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!scalar_bool(transaction, restart_guard_sql, 4,
            (const char *const[]){task_id, updated_at, expected_job, stage},
            &guard, error)) goto done;
    if (!guard) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "task or recovery ledger changed or is unsettled");
        goto done;
    }
    if (!vr_task_ownership_blockers(transaction, task_id, blockers,
                                    sizeof(blockers), error)) goto done;
    if (blockers[0] != '\0') {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "task or recovery ledger changed or is unsettled");
        goto done;
    }
    if (!scalar_bool(transaction, publication_fence_sql, 1,
                     (const char *const[]){task_id}, &blocked, error)) goto done;
    if (!blocked &&
        !scalar_bool(transaction, cleanup_blocked_sql, 1,
                     (const char *const[]){task_id}, &blocked, error)) goto done;
    if (blocked) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "a queued, successful or uncertain publication blocks restart; verify external outcome first");
        goto done;
    }
    if (!vr_db_transaction_query(transaction, latest_workflow_sql, 1,
               (const char *const[]){task_id}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "recent recovery workflow lookup returned an invalid result");
        goto done;
    }
    if (vr_db_result_rows(result) == 1U) {
        const char *state = vr_db_result_value(result, 0U, 0U, NULL);
        const char *current_stage = vr_db_result_value(result, 0U, 1U, NULL);
        if (state != NULL && strcmp(state, "unknown") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "uncertain external workflow must be reconciled first");
            goto done;
        }
        if (state != NULL && (strcmp(state, "running") == 0 ||
                              strcmp(state, "paused") == 0)) {
            (void)current_stage;
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another workflow is active or paused; stop or resume it before restarting");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (!scalar_bool(transaction, asset_guard_sql, 2,
                     (const char *const[]){task_id, stage}, &guard, error)) goto done;
    if (!guard) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "stage cannot resume because its required media evidence is missing");
        goto done;
    }
    if (!vr_db_transaction_query(transaction, insert_sql, 3,
            (const char *const[]){task_id, stage, configuration},
            &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "recovery admission did not create a durable stage job");
        goto done;
    }
    const char *id = vr_db_result_value(result, 0U, 0U, NULL);
    if (id == NULL || strlen(id) != 36U) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "recovery admission returned an invalid stage job ID");
        goto done;
    }
    memcpy(job_id, id, 37U);
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    vr_error_clear(error);
    okay = true;
    status = 200;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    if (!okay && error->code == VR_ERROR_LOCK_BUSY)
        vr_error_set(error, VR_ERROR_CONFLICT, "another worker is changing a recovery ledger");
    return status;
}

static bool append_text(char **buffer, size_t *length, size_t *capacity,
                        const char *text, size_t text_length) {
    size_t needed;
    char *grown;
    if (text_length > SIZE_MAX - *length - 1U) return false;
    needed = *length + text_length + 1U;
    if (needed > VR_RECENT_RESUME_RESULTS_LIMIT) return false;
    if (needed > *capacity) {
        size_t next = *capacity == 0U ? 1024U : *capacity;
        while (next < needed) {
            if (next > VR_RECENT_RESUME_RESULTS_LIMIT / 2U) {
                next = VR_RECENT_RESUME_RESULTS_LIMIT;
                break;
            }
            next *= 2U;
        }
        grown = realloc(*buffer, next);
        if (grown == NULL) return false;
        *buffer = grown;
        *capacity = next;
    }
    memcpy(*buffer + *length, text, text_length);
    *length += text_length;
    (*buffer)[*length] = '\0';
    return true;
}

static bool result_item(vr_db_pool *database, const char *task_id,
                        const char *job_id, const char *status,
                        const char *detail, char **json, size_t *length,
                        vr_error *error) {
    static const char item_sql[] =
        "SELECT jsonb_build_object('task_id',$1::uuid,'job_id',$2::uuid,"
        "'status',$3::text,'detail',$4::text)::text";
    vr_db_result *result = NULL;
    const char *item;
    bool okay = false;
    if (!vr_db_query_params(database, item_sql, 4,
            (const char *const[]){task_id, job_id, status, detail},
            &result, error)) return false;
    item = vr_db_result_value(result, 0U, 0U, length);
    if (item == NULL || (*json = malloc(*length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to serialize recent recovery result");
    } else {
        memcpy(*json, item, *length + 1U);
        okay = true;
    }
    vr_db_result_free(result);
    return okay;
}

static int resume_one(vr_db_pool *database, const char *storage_root,
                      const vr_db_result *rows, size_t index,
                      char job_id[37], const char **stage,
                      vr_error *error) {
    const char *task_id = vr_db_result_value(rows, index, 0U, NULL);
    const char *updated_at = vr_db_result_value(rows, index, 1U, NULL);
    const char *source_type = vr_db_result_value(rows, index, 2U, NULL);
    const char *source_url = vr_db_result_value(rows, index, 3U, NULL);
    const char *license = vr_db_result_value(rows, index, 4U, NULL);
    const char *native_job = vr_db_result_value(rows, index, 5U, NULL);
    const char *native_stage = vr_db_result_value(rows, index, 6U, NULL);
    const char *native_state = vr_db_result_value(rows, index, 7U, NULL);
    const char *subtitle_job = vr_db_result_value(rows, index, 8U, NULL);
    const char *subtitle_request = vr_db_result_value(rows, index, 9U, NULL);
    const char *raw_key = vr_db_result_value(rows, index, 10U, NULL);
    const char *has_srt = vr_db_result_value(rows, index, 11U, NULL);
    const char *configuration = NULL;
    static const char download_config[] =
        "{\"auto_publish\":false,\"auto_publish_platforms\":[],"
        "\"auto_dub_p2\":false,\"historical_adoption\":true,"
        "\"standalone_subtitle_runtime_profile\":true}";
    static const char allowed_stages[][9] = {
        "download", "subtitle", "render", "dubbing"
    };

    job_id[0] = '\0';
    *stage = NULL;
    if (task_id == NULL || updated_at == NULL || source_type == NULL ||
        license == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "recovery candidate is incomplete");
        return 500;
    }
    if (strcmp(license, "unknown") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "source_license=unknown; add proof before auto publish");
        return 409;
    }
    if (native_job != NULL) {
        bool allowed = false;
        for (size_t i = 0U; i < sizeof(allowed_stages) / sizeof(allowed_stages[0]); ++i) {
            if (native_stage != NULL && strcmp(native_stage, allowed_stages[i]) == 0) {
                allowed = true;
                *stage = allowed_stages[i];
                break;
            }
        }
        if (!allowed) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "only failed, reversible V2 stages can be resumed");
            return 409;
        }
        if (native_state == NULL || strcmp(native_state, "failed") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "latest native operation is not failed");
            return 409;
        }
        return restart_new_workflow(database, task_id, updated_at, native_job,
                                    *stage, NULL, job_id, error);
    }

    if (subtitle_job != NULL) {
        vr_json_document *document = NULL;
        vr_json_value root;
        vr_json_value selected;
        size_t request_length;
        const char *saved_input = NULL;
        size_t saved_input_length = 0U;
        if (subtitle_request == NULL) {
            vr_error_set(error, VR_ERROR_CONFLICT, "subtitle job request is empty");
            return 409;
        }
        request_length = strlen(subtitle_request);
        if (
            !vr_json_parse(subtitle_request, request_length, 2U * 1024U * 1024U,
                           &document, error) || !vr_json_root_is_object(document)) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_CONFLICT, "subtitle job request is empty");
            return 409;
        }
        root = vr_json_root_value(document);
        if (vr_json_value_size(document, root) == 0U) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_CONFLICT, "subtitle job request is empty");
            return 409;
        }
        selected = vr_json_object_get_value(document, root, "input");
        if (raw_key == NULL) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "saved subtitle input is no longer available; restore source media first");
            return 409;
        }
        if (!vr_json_value_is_object(document, selected) ||
            !vr_json_value_is_string(document,
                vr_json_object_get_value(document, selected, "key"),
                &saved_input, &saved_input_length) ||
            strlen(raw_key) != saved_input_length ||
            memcmp(saved_input, raw_key, saved_input_length) != 0) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "saved subtitle input differs from current raw asset; verify before retrying");
            return 409;
        }
        selected = vr_json_object_get_value(document, root, "selective_retranslate");
        if (vr_json_value_is_object(document, selected) &&
            vr_json_value_size(document, selected) > 0U) {
            vr_json_document_free(document);
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "selective historical retranslation needs explicit resume");
            return 409;
        }
        vr_json_document_free(document);
        *stage = "subtitle";
        return vr_subtitle_resume_recent(database, storage_root, task_id,
            updated_at, subtitle_job, subtitle_request, raw_key, job_id, error);
    }
    if (strcmp(source_type, "youtube") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "no subtitle job found to resume");
        return 409;
    }
    if (source_url == NULL) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube source URL missing");
        return 409;
    }
    if (!vr_youtube_video_id_from_url(source_url, (char[12]){0}, error)) return 400;
    if (raw_key != NULL) {
        if (has_srt != NULL && strcmp(has_srt, "t") == 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "subtitle history is missing; verify existing SRT before restarting");
            return 409;
        }
        *stage = "subtitle";
        return vr_subtitle_resume_recent(database, storage_root, task_id,
            updated_at, NULL, NULL, raw_key, job_id, error);
    }
    *stage = "download";
    configuration = download_config;
    return restart_new_workflow(database, task_id, updated_at, NULL,
                                *stage, configuration, job_id, error);
}

int vr_task_resume_failed_recent_json(vr_db_pool *database,
                                      const char *storage_root,
                                      int64_t window_hours, int64_t limit,
                                      char **json, vr_error *error) {
    vr_db_result *rows = NULL;
    char *items = NULL;
    size_t items_length = 0U;
    size_t items_capacity = 0U;
    size_t resumed = 0U;
    size_t skipped = 0U;
    size_t failed = 0U;
    int status = 500;
    *json = NULL;
    if (database == NULL || storage_root == NULL || json == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid recent recovery request");
        return 400;
    }
    if (window_hours < 1 || window_hours > 168 || limit < 1 || limit > 500) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "window_hours must be 1..168 and limit 1..500");
        return 400;
    }
    vr_error_clear(error);
    char hours_text[16], limit_text[16];
    (void)snprintf(hours_text, sizeof(hours_text), "%lld", (long long)window_hours);
    (void)snprintf(limit_text, sizeof(limit_text), "%lld", (long long)limit);
    if (!vr_db_query_params(database, candidate_sql, 2,
            (const char *const[]){hours_text, limit_text}, &rows, error)) goto done;
    if (vr_db_result_type(rows) != VR_DB_RESULT_ROWS ||
        vr_db_result_columns(rows) != 12U ||
        vr_db_result_rows(rows) > (size_t)limit) {
        vr_error_set(error, VR_ERROR_INTERNAL, "recent recovery selection returned an invalid result");
        goto done;
    }
    for (size_t index = 0U; index < vr_db_result_rows(rows); ++index) {
        const char *task_id = vr_db_result_value(rows, index, 0U, NULL);
        char job_id[37];
        char detail_copy[256];
        const char *stage = NULL;
        char *item = NULL;
        size_t item_length = 0U;
        const char *item_status;
        const char *detail;
        int admission;
        if (error != NULL) vr_error_clear(error);
        admission = resume_one(database, storage_root, rows, index, job_id, &stage, error);
        if (admission == 200) {
            ++resumed;
            item_status = "queued";
            detail = stage == NULL ? "" : stage;
        } else if (error->code == VR_ERROR_CONFLICT ||
                   error->code == VR_ERROR_INVALID_ARGUMENT ||
                   error->code == VR_ERROR_NOT_FOUND) {
            ++skipped;
            item_status = "skipped";
            (void)snprintf(detail_copy, sizeof(detail_copy), "%s", error->message);
            detail = detail_copy;
        } else {
            ++failed;
            item_status = "error";
            detail = "recovery admission failed";
        }
        if (!result_item(database, task_id,
                admission == 200 ? job_id : NULL, item_status, detail,
                &item, &item_length, error)) goto done;
        if (items_length > 0U && !append_text(&items, &items_length,
                                              &items_capacity, ",", 1U)) {
            free(item);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "recent recovery result exceeded its response limit");
            goto done;
        }
        if (!append_text(&items, &items_length, &items_capacity, item, item_length)) {
            free(item);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "recent recovery result exceeded its response limit");
            goto done;
        }
        free(item);
    }
    {
        static const char wrapper[] =
            "{\"window_hours\":%lld,\"matched_count\":%zu,"
            "\"resumed_count\":%zu,\"skipped_count\":%zu,"
            "\"failed_count\":%zu,\"results\":[%s]}";
        const int length = snprintf(NULL, 0, wrapper, (long long)window_hours,
            vr_db_result_rows(rows), resumed, skipped, failed,
            items == NULL ? "" : items);
        if (length < 0 || (size_t)length > VR_RECENT_RESUME_RESULTS_LIMIT ||
            (*json = malloc((size_t)length + 1U)) == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to serialize recent recovery response");
            goto done;
        }
        (void)snprintf(*json, (size_t)length + 1U, wrapper,
            (long long)window_hours, vr_db_result_rows(rows),
            resumed, skipped, failed, items == NULL ? "" : items);
    }
    vr_error_clear(error);
    status = 200;
done:
    vr_db_result_free(rows);
    free(items);
    if (status != 200) {
        free(*json);
        *json = NULL;
        status = error->code == VR_ERROR_INVALID_ARGUMENT ? 400 :
                 error->code == VR_ERROR_NOT_FOUND ? 404 : 500;
    }
    return status;
}
