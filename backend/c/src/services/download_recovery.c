#define _POSIX_C_SOURCE 200809L
#include "videoroll/download_recovery.h"
#include "videoroll/storage.h"
#include "videoroll/task_publish_reconcile.h"
#include "videoroll/youtube_sources.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Port of Rust scheduler::recover_missing_download. Does not execute a download;
 * it only admits a proven, download-only generation for the existing worker. */
static bool query(vr_db_transaction *tx, const char *sql, int count,
                  const char *const params[], size_t columns,
                  vr_db_result **row, vr_error *error) {
    if (!vr_db_transaction_query(tx, sql, count, params, row, error)) return false;
    if (vr_db_result_type(*row) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(*row) > 1U || vr_db_result_columns(*row) != columns) {
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid source recovery query result");
        return false;
    }
    return true;
}
static bool flag(vr_db_transaction *tx, const char *sql, const char *parameter,
                 bool *value, vr_error *error) {
    vr_db_result *row = NULL;
    const char *cell;
    bool okay = query(tx, sql, 1, (const char *const[]){parameter}, 1U, &row, error);
    cell = okay && vr_db_result_rows(row) == 1U
        ? vr_db_result_value(row, 0U, 0U, NULL) : NULL;
    if (cell == NULL || (strcmp(cell, "t") != 0 && strcmp(cell, "f") != 0)) {
        if (okay) vr_error_set(error, VR_ERROR_INTERNAL, "invalid source recovery flag");
        okay = false;
    } else {
        *value = strcmp(cell, "t") == 0;
    }
    vr_db_result_free(row);
    return okay;
}

bool vr_download_recover_missing(vr_db_transaction *tx,
                                 const char *storage_root, const char *task_id,
                                 bool *queued, vr_error *error) {
    static const char locked_task[] =
        "SELECT source_url FROM tasks t WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND source_type::text='youtube' AND status::text NOT IN ('published','publishing','canceled')"
        " AND source_license::text<>'unknown'"
        " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL FOR UPDATE";
    static const char latest_flow[] =
        "SELECT id::text,state,(jsonb_typeof(configuration)='object' AND configuration ? 'source_recovery')"
        " FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE";
    static const char active_recovery[] =
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='download'"
        " AND state IN ('pending','running'))";
    static const char recovery_fence[] =
        "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage IN ('publish','sau_publish')"
        " AND NOT (state='succeeded' AND COALESCE(result->>'skipped','')<>''))"
        " OR EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||$1::uuid::text"
        " AND (status NOT IN ('completed','succeeded','failed','canceled') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL))"
        " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid)"
        " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid)";
    static const char proof_query[] =
        "WITH receipt AS (SELECT id,state,result FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC,id DESC LIMIT 1),"
        " raw AS (SELECT id,storage_key,sha256,size_bytes FROM assets WHERE task_id=$1::uuid"
        " AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE)"
        " SELECT receipt.id::text, raw.id::text, raw.storage_key,"
        " jsonb_build_object('asset_id',raw.id,'storage_key',raw.storage_key,"
        " 'sha256',lower(raw.sha256),'size_bytes',raw.size_bytes,'video_id',$2::text)::text"
        " FROM receipt CROSS JOIN raw WHERE receipt.state='succeeded' AND raw.size_bytes>0"
        " AND raw.sha256 ~ '^[0-9A-Fa-f]{64}$'"
        " AND left(raw.storage_key,length('v2/raw/'||$1::uuid::text||'/'))='v2/raw/'||$1::uuid::text||'/'"
        " AND receipt.result->'storage_key'=to_jsonb(raw.storage_key)"
        " AND CASE WHEN jsonb_typeof(receipt.result->'sha256')='string'"
        " THEN lower(receipt.result->>'sha256')=lower(raw.sha256) ELSE true END"
        " AND CASE WHEN jsonb_typeof(receipt.result->'size_bytes')='number'"
        " AND (receipt.result->>'size_bytes') ~ '^-?[0-9]+$'"
        " THEN CASE WHEN (receipt.result->>'size_bytes')::numeric BETWEEN"
        " -9223372036854775808::numeric AND 9223372036854775807::numeric"
        " THEN (receipt.result->>'size_bytes')::numeric=raw.size_bytes ELSE true END ELSE true END";
    static const char object_lock[] =
        "SELECT state FROM storage_objects WHERE storage_key=$1 FOR UPDATE";
    static const char workdir_lock[] =
        "SELECT state FROM storage_workdirs WHERE path_key='v2/raw/'||$1::uuid::text FOR UPDATE";
    static const char admit[] =
        "WITH next AS (SELECT COALESCE(MAX(generation),0)+1 AS generation"
        " FROM vr2_workflows WHERE task_id=$1::uuid),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','download',"
        " jsonb_build_object('source_recovery',$2::jsonb,'auto_publish',false,"
        " 'auto_publish_platforms','[]'::jsonb,'auto_dub_p2',false) FROM next RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        " request_json,max_attempts,runtime_engine) SELECT gen_random_uuid(),id,$1::uuid,'download',"
        " generation,'vr2:'||id::text||':download:'||generation::text,'{}'::jsonb,4,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING),"
        " pin AS (INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " SELECT $5::text,'workflow',id,'video_raw' FROM workflow WHERE $6::boolean ON CONFLICT DO NOTHING),"
        " task AS (UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,"
        " updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.source_recovery_started',"
        " jsonb_build_object('previous_download_job',$3::uuid,'asset_id',$4::uuid,'generation',generation)"
        " FROM workflow) SELECT id::text FROM workflow";
    vr_db_result *row = NULL;
    bool blocked = false, live_object = false, deleting_object = false, okay = false;
    const char *value;
    char video_id[12], blockers[1024];
    char *receipt_id = NULL, *asset_id = NULL, *key = NULL, *proof = NULL;
    if (tx == NULL || storage_root == NULL || task_id == NULL || queued == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid recovery admission");
        return false;
    }
    *queued = false;
    vr_error_clear(error);
    if (!query(tx, locked_task, 1, (const char *const[]){task_id}, 1U, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) goto refuse;
    value = vr_db_result_value(row, 0U, 0U, NULL);
    if (value == NULL || !vr_youtube_video_id_from_url(value, video_id, error)) goto refuse;
    vr_db_result_free(row); row = NULL;

    if (!query(tx, latest_flow, 1, (const char *const[]){task_id}, 3U, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) goto refuse;
    const char *flow_id = vr_db_result_value(row, 0U, 0U, NULL);
    const char *state = vr_db_result_value(row, 0U, 1U, NULL);
    const char *is_recovery = vr_db_result_value(row, 0U, 2U, NULL);
    if (flow_id == NULL || state == NULL || is_recovery == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "source recovery workflow incomplete"); goto done;
    }
    if (strcmp(state, "running") == 0 && strcmp(is_recovery, "t") == 0) {
        okay = flag(tx, active_recovery, flow_id, queued, error);
        goto done;
    }
    if (strcmp(state, "succeeded") != 0 && strcmp(state, "failed") != 0 &&
        strcmp(state, "canceled") != 0) goto refuse;
    vr_db_result_free(row); row = NULL;
    if (!vr_task_ownership_blockers(tx, task_id, blockers, sizeof(blockers), error)) goto done;
    if (blockers[0] != '\0') goto refuse;
    if (!vr_task_publication_cleanup_blocked(tx, task_id, &blocked, error)) goto done;
    if (blocked) goto refuse;
    if (!flag(tx, recovery_fence, task_id, &blocked, error)) goto done;
    if (blocked) goto refuse;

    if (!query(tx, proof_query, 2, (const char *const[]){task_id,video_id}, 4U, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) goto refuse;
    value = vr_db_result_value(row, 0U, 2U, NULL);
    if (value == NULL || !vr_storage_key_valid(value, strlen(value))) goto refuse;
    const char *receipt = vr_db_result_value(row, 0U, 0U, NULL);
    const char *asset = vr_db_result_value(row, 0U, 1U, NULL);
    const char *proof_json = vr_db_result_value(row, 0U, 3U, NULL);
    if (receipt == NULL || asset == NULL || proof_json == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "source recovery proof incomplete"); goto done;
    }
    key = strdup(value); receipt_id = strdup(receipt); asset_id = strdup(asset); proof = strdup(proof_json);
    if (key == NULL || receipt_id == NULL || asset_id == NULL || proof == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "copy source recovery proof"); goto done;
    }
    vr_db_result_free(row); row = NULL;
    bool exists=false,regular=false,nonempty=false;
    if (!vr_storage_probe_leaf(storage_root,key,&exists,&regular,&nonempty,error)) goto done;
    /* Rust symlink_metadata: any existing leaf, including an empty file,
       directory or device, refuses recovery. Never open the object's data. */
    if (exists) goto refuse;

    if (!query(tx, object_lock, 1, (const char *const[]){key}, 1U, &row, error)) goto done;
    value = vr_db_result_rows(row) == 1U ? vr_db_result_value(row, 0U, 0U, NULL) : NULL;
    live_object = value != NULL && strcmp(value,"live") == 0;
    deleting_object = value != NULL && strcmp(value,"deleting") == 0;
    vr_db_result_free(row); row = NULL;
    if (!query(tx, workdir_lock, 1, (const char *const[]){task_id}, 1U, &row, error)) goto done;
    value = vr_db_result_rows(row) == 1U ? vr_db_result_value(row, 0U, 0U, NULL) : NULL;
    if (deleting_object || (value != NULL && strcmp(value,"deleting") == 0)) goto refuse;
    vr_db_result_free(row); row = NULL;
    if (!query(tx, admit, 6, (const char *const[]){task_id,proof,receipt_id,asset_id,key,
                                  live_object ? "true" : "false"}, 1U, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "source recovery generation was not created"); goto done;
    }
    *queued = true;
refuse:
    vr_error_clear(error);
    okay = true;
done:
    vr_db_result_free(row);
    free(receipt_id); free(asset_id); free(key); free(proof);
    return okay;
}
