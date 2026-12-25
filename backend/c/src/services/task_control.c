#define _POSIX_C_SOURCE 200809L

#include "videoroll/task_control.h"

#include "videoroll/crypto.h"
#include "videoroll/task_publish_reconcile.h"
#include "videoroll/publish_cancel_reconcile.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char lock_task_sql[] =
    "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE";
static const char lock_ledgers_sql[] =
    "LOCK TABLE pipeline_runs,operation_inbox,subtitle_jobs,render_jobs,"
    "render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events "
    "IN SHARE ROW EXCLUSIVE MODE NOWAIT";
static const char task_state_sql[] =
    "SELECT upper(status::text),upper(stopped_status::text),runtime_owner "
    "FROM tasks WHERE id=$1::uuid";
static const char failed_live_sql[] =
    "SELECT EXISTS(SELECT 1 FROM subtitle_jobs j WHERE j.task_id=$1::uuid"
    " AND j.status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=$1::uuid"
    " AND j.status::text IN ('queued','running'))"
    " OR EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
    " WHERE j.task_id=$1::uuid AND w.task_id=$1::uuid"
    " AND w.state IN ('running','paused') AND w.current_stage=j.stage"
    " AND w.generation=j.generation"
    " AND j.stage IN ('download','subtitle','render','dubbing')"
    " AND j.state IN ('pending','running','awaiting'))";
static const char task_fence_sql[] =
    "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid"
    " AND stage IN ('publish','sau_publish')"
    " AND state IN ('pending','queued','running','awaiting','dispatching','accepted','unknown'))"
    " OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid"
    " AND (state::text IN ('draft','submitting','unknown')"
    " OR lease_owner IS NOT NULL OR lease_until IS NOT NULL OR upload_active"
    " OR (state::text='submitted' AND NULLIF(external_id,'') IS NULL"
    " AND NULLIF(external_url,'') IS NULL AND NULLIF(bvid,'') IS NULL"
    " AND NULLIF(aid,'') IS NULL)))"
    " OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid"
    " AND state NOT IN ('succeeded','failed','partial_failed'))"
    " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid"
    " AND state<>'published')"
    " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid"
    " AND state NOT IN ('submitted','published','failed'))"
    " OR EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state='unknown')";
static const char control_flows_sql[] =
    "SELECT id::text,state,current_stage,generation::text FROM vr2_workflows"
    " WHERE task_id=$1::uuid AND state IN ('running','paused','unknown')"
    " ORDER BY generation DESC FOR UPDATE";
static const char current_job_sql[] =
    "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid"
    " AND task_id=$2::uuid AND stage=$3 AND generation=$4::integer"
    " AND state IN ('pending','running','awaiting'))"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$2::uuid"
    " AND generation>$4::integer)";
static const char historical_runs_sql[] =
    "SELECT id::text,engine,state,external_run_id FROM pipeline_runs"
    " WHERE task_id=$1::uuid"
    " AND state NOT IN ('succeeded','failed','canceled','completed','superseded')"
    " FOR UPDATE";
static const char add_cancel_outbox_sql[] =
    "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,"
    "args_json,operation_key,status)"
    " SELECT $1::uuid,'workflow.cancel','pipeline_run',$2::text,'subtitle_service.cancel_workflow_run',"
    "jsonb_build_object('args',jsonb_build_array($2::text,$3::text),'queue','subtitle-control'),"
    "$4::text,'pending'"
    " WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$4)";
static const char cancel_run_sql[] =
    "UPDATE pipeline_runs SET state='cancel_requested',updated_at=now() WHERE id=$1::uuid";
static const char render_jobs_lock_sql[] =
    "SELECT id FROM operation_inbox WHERE workflow_id=$1::uuid"
    " AND runtime_engine='rust-v2' AND stage IN ('render','dubbing')"
    " AND status='awaiting' ORDER BY id FOR UPDATE";
static const char pause_render_executions_sql[] =
    "UPDATE render_executions e SET state='paused',"
    " lease_until=CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END,"
    " error_message='workflow paused',finished_at=NULL,updated_at=now()"
    " FROM operation_inbox j,pipeline_runs w,tasks t"
    " WHERE e.runtime_engine='rust-v2' AND e.workflow_id=$1::uuid"
    " AND e.state IN ('queued','running','uploading','paused')"
    " AND j.id=e.job_id AND j.runtime_engine='rust-v2'"
    " AND j.stage IN ('render','dubbing') AND j.status='awaiting'"
    " AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id"
    " AND j.external_ticket=e.id::text"
    " AND w.id=e.workflow_id AND w.engine='rust-v2' AND w.task_id=e.task_id"
    " AND t.id=e.task_id AND t.runtime_owner='rust'";
static const char queue_subtitle_jobs_sql[] =
    "UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,"
    "updated_at=now() FROM vr2_jobs j WHERE j.workflow_id=$1::uuid"
    " AND j.stage='subtitle' AND s.id=j.id AND s.operation_key=j.operation_key"
    " AND s.status::text='running'";
static const char pause_workflow_sql[] =
    "UPDATE vr2_workflows SET state='paused',updated_at=now() WHERE id=$1::uuid";
static const char resume_workflow_sql[] =
    "UPDATE vr2_workflows SET state='running',updated_at=now() WHERE id=$1::uuid";
static const char stop_task_sql[] =
    "UPDATE tasks SET stopped_status=lower($1)::task_status,"
    "status='canceled'::task_status,updated_at=now() WHERE id=$2::uuid";
static const char resume_task_sql[] =
    "UPDATE tasks SET status=lower($1)::task_status,stopped_status=NULL,updated_at=now()"
    " WHERE id=$2::uuid";
static const char insert_event_from_status_sql[] =
    "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " VALUES($1::uuid,$2::uuid,NULL,'workflow.legacy_task_stopped',"
    "jsonb_build_object('from_status',$3::text))";
static const char insert_event_restored_sql[] =
    "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " VALUES($1::uuid,$2::uuid,NULL,'workflow.legacy_task_resumed',"
    "jsonb_build_object('restored_status',$3::text))";

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    if (error->code == VR_ERROR_INVALID_ARGUMENT) return 400;
    if (error->code == VR_ERROR_NOT_FOUND) return 404;
    if (error->code == VR_ERROR_CONFLICT || error->code == VR_ERROR_LOCK_BUSY) return 409;
    return 500;
}

static bool uuid_valid(const char *value) {
    if (value == NULL || strlen(value) != 36U) return false;
    for (size_t index = 0U; index < 36U; ++index) {
        const unsigned char byte = (unsigned char)value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') return false;
        } else if (!isxdigit(byte)) return false;
    }
    return true;
}

static bool new_uuid(char output[37]) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t cursor = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) return false;
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (size_t index = 0U; index < sizeof(bytes); ++index) {
        if (index == 4U || index == 6U || index == 8U || index == 10U)
            output[cursor++] = '-';
        output[cursor++] = digits[bytes[index] >> 4U];
        output[cursor++] = digits[bytes[index] & 0x0fU];
    }
    output[cursor] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static bool command(vr_db_transaction *transaction, const char *sql,
                    int parameter_count, const char *const parameters[],
                    vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, error)) return false;
    vr_db_result_free(result);
    return true;
}

static bool query_one(vr_db_transaction *transaction, const char *sql,
                      int parameter_count, const char *const parameters[],
                      vr_db_result **output, vr_error *error) {
    *output = NULL;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, output, error)) return false;
    if (vr_db_result_type(*output) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(*output) != 1U || vr_db_result_columns(*output) == 0U) {
        vr_db_result_free(*output);
        *output = NULL;
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "task control query returned an unexpected result");
        return false;
    }
    return true;
}

static bool value_copy(const vr_db_result *result, size_t row, size_t column,
                       char *output, size_t capacity) {
    size_t length = 0U;
    const char *value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length >= capacity) return false;
    memcpy(output, value, length);
    output[length] = '\0';
    return true;
}

static bool read_boolean(vr_db_result *result, bool *value) {
    const char *text = vr_db_result_value(result, 0U, 0U, NULL);
    if (text == NULL) return false;
    if (strcmp(text, "t") == 0 || strcmp(text, "true") == 0) {
        *value = true;
        return true;
    }
    if (strcmp(text, "f") == 0 || strcmp(text, "false") == 0) {
        *value = false;
        return true;
    }
    return false;
}

static bool lock_task(vr_db_transaction *transaction, const char *task_id,
                      vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {task_id};
    if (!vr_db_transaction_query(transaction, lock_task_sql, 1,
                                 parameters, &result, error)) return false;
    const size_t rows = vr_db_result_rows(result);
    vr_db_result_free(result);
    if (rows == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        return false;
    }
    if (rows != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task lock returned multiple rows");
        return false;
    }
    return true;
}

static bool read_task_state(vr_db_transaction *transaction, const char *task_id,
                            char status[32], char stopped[32], char owner[32],
                            vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {task_id};
    if (!query_one(transaction, task_state_sql, 1, parameters, &result, error)) return false;
    if (!value_copy(result, 0U, 0U, status, 32U) ||
        (!vr_db_result_is_null(result, 0U, 1U) &&
         !value_copy(result, 0U, 1U, stopped, 32U)) ||
        !value_copy(result, 0U, 2U, owner, 32U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "task control state exceeds its limit");
        return false;
    }
    if (vr_db_result_is_null(result, 0U, 1U)) stopped[0] = '\0';
    vr_db_result_free(result);
    return true;
}

static bool task_stoppable(const char *status) {
    static const char *const values[] = {
        "CREATED", "INGESTED", "DOWNLOADED", "AUDIO_EXTRACTED", "ASR_DONE",
        "TRANSLATED", "SUBTITLE_READY", "RENDERED", "READY_FOR_REVIEW", "APPROVED"
    };
    for (size_t index = 0U; index < sizeof(values) / sizeof(values[0]); ++index)
        if (strcmp(status, values[index]) == 0) return true;
    return false;
}

static bool task_has_live_failed_work(vr_db_transaction *transaction,
                                      const char *task_id, bool *live,
                                      vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {task_id};
    if (!query_one(transaction, failed_live_sql, 1, parameters, &result, error))
        return false;
    const bool valid = read_boolean(result, live);
    vr_db_result_free(result);
    if (!valid) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "failed task live-work query returned an invalid result");
        return false;
    }
    return true;
}

static bool task_control_fence(vr_db_transaction *transaction,
                               const char *task_id, vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {task_id};
    bool blocked = false;
    if (!query_one(transaction, task_fence_sql, 1, parameters, &result, error)) return false;
    const bool valid = read_boolean(result, &blocked);
    vr_db_result_free(result);
    if (!valid) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task control fence returned an invalid result");
        return false;
    }
    if (blocked) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "unsettled publication or external workflow prevents task control");
        return false;
    }
    return true;
}

static bool control_flow(vr_db_transaction *transaction, const char *task_id,
                         bool *found, char workflow_id[37], char state[16],
                         char stage[24], vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {task_id};
    *found = false;
    if (!vr_db_transaction_query(transaction, control_flows_sql, 1,
                                 parameters, &result, error)) return false;
    const size_t rows = vr_db_result_rows(result);
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS || rows > 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "multiple active native workflows require reconciliation");
        return false;
    }
    if (rows == 0U) {
        vr_db_result_free(result);
        return true;
    }
    char generation[24];
    if (!value_copy(result, 0U, 0U, workflow_id, 37U) ||
        !value_copy(result, 0U, 1U, state, 16U) ||
        !value_copy(result, 0U, 2U, stage, 24U) ||
        !value_copy(result, 0U, 3U, generation, sizeof(generation))) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "native workflow fields exceed their limit");
        return false;
    }
    vr_db_result_free(result);
    const char *current_parameters[4] = {workflow_id, task_id, stage, generation};
    bool current = false;
    if (!query_one(transaction, current_job_sql, 4, current_parameters,
                   &result, error)) return false;
    const bool valid = read_boolean(result, &current);
    vr_db_result_free(result);
    if (!valid) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "native workflow current-job query returned an invalid result");
        return false;
    }
    if (strcmp(state, "unknown") == 0 || !current ||
        (strcmp(stage, "download") != 0 && strcmp(stage, "subtitle") != 0 &&
         strcmp(stage, "render") != 0 && strcmp(stage, "dubbing") != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "native workflow lacks a current reversible job");
        return false;
    }
    *found = true;
    return true;
}

static bool insert_event(vr_db_transaction *transaction, const char *sql,
                         const char *workflow_id, const char *detail_value,
                         vr_error *error) {
    char event_id[37];
    const char *parameters[3];
    if (!new_uuid(event_id)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create workflow event ID");
        return false;
    }
    parameters[0] = event_id;
    parameters[1] = workflow_id;
    parameters[2] = detail_value;
    return command(transaction, sql, 3, parameters, error);
}

static bool legacy_control_fence(vr_db_transaction *transaction,
                                 const char *task_id, const char *owner,
                                 vr_error *error) {
    char blockers[512];
    if (strcmp(owner, "rust") == 0) return true;
    if (strcmp(owner, "python") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "unknown task runtime owner");
        return false;
    }
    if (!vr_task_ownership_blockers(transaction, task_id, blockers,
                                    sizeof(blockers), error)) return false;
    if (blockers[0] != '\0') {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "historical task requires reconciliation before control: %s",
                     blockers);
        return false;
    }
    return true;
}

static bool stop_historical_runs(vr_db_transaction *transaction,
                                 const char *task_id, const char *owner,
                                 vr_error *error) {
    vr_db_result *result = NULL;
    char blockers[512];
    const char *parameters[1] = {task_id};
    if (strcmp(owner, "rust") == 0) return true;
    if (strcmp(owner, "python") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "unknown task runtime owner");
        return false;
    }
    if (!vr_task_ownership_blockers(transaction, task_id, blockers,
                                    sizeof(blockers), error)) return false;
    if (blockers[0] != '\0' && strcmp(blockers, "active_workflow") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "historical task requires reconciliation before stop: %s",
                     blockers);
        return false;
    }
    if (!vr_db_transaction_query(transaction, historical_runs_sql, 1,
                                 parameters, &result, error)) return false;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "historical workflow query returned an unexpected result");
        return false;
    }
    const size_t rows = vr_db_result_rows(result);
    for (size_t index = 0U; index < rows; ++index) {
        char run_id[37];
        char engine[32];
        char state[32];
        char external[2048];
        if (!value_copy(result, index, 0U, run_id, sizeof(run_id)) ||
            !value_copy(result, index, 1U, engine, sizeof(engine)) ||
            !value_copy(result, index, 2U, state, sizeof(state))) {
            vr_db_result_free(result);
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "historical workflow fields exceed their limit");
            return false;
        }
        if (strcmp(engine, "hatchet") != 0 ||
            (strcmp(state, "queued") != 0 && strcmp(state, "submitting") != 0 &&
             strcmp(state, "submitted") != 0 && strcmp(state, "running") != 0 &&
             strcmp(state, "waiting") != 0 && strcmp(state, "launch_failed") != 0 &&
             strcmp(state, "cancel_requested") != 0)) {
            vr_db_result_free(result);
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "historical workflow needs explicit reconciliation before stop");
            return false;
        }
        const bool has_external = !vr_db_result_is_null(result, index, 3U);
        external[0] = '\0';
        if (has_external &&
            !value_copy(result, index, 3U, external, sizeof(external))) {
            vr_db_result_free(result);
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "historical external workflow ID exceeds its limit");
            return false;
        }
        if (has_external && external[0] != '\0') {
            char event_id[37];
            char operation_key[64];
            const char *outbox_parameters[4];
            if (!new_uuid(event_id)) {
                vr_db_result_free(result);
                vr_error_set(error, VR_ERROR_INTERNAL,
                             "unable to create cancellation event ID");
                return false;
            }
            const int key_length = snprintf(operation_key, sizeof(operation_key),
                                            "workflow-cancel:%s", run_id);
            if (key_length < 0 || (size_t)key_length >= sizeof(operation_key)) {
                vr_db_result_free(result);
                vr_error_set(error, VR_ERROR_INTERNAL,
                             "historical workflow cancellation key exceeds its limit");
                return false;
            }
            outbox_parameters[0] = event_id;
            outbox_parameters[1] = run_id;
            outbox_parameters[2] = external;
            outbox_parameters[3] = operation_key;
            if (!command(transaction, add_cancel_outbox_sql, 4,
                         outbox_parameters, error)) {
                vr_db_result_free(result);
                return false;
            }
        }
        if (!command(transaction, cancel_run_sql, 1,
                     (const char *const[]){run_id}, error)) {
            vr_db_result_free(result);
            return false;
        }
    }
    vr_db_result_free(result);
    return true;
}

static bool stop_remote_render(vr_db_transaction *transaction,
                               const char *workflow_id, vr_error *error) {
    vr_db_result *result = NULL;
    const char *parameters[1] = {workflow_id};
    if (!vr_db_transaction_query(transaction, render_jobs_lock_sql, 1,
                                 parameters, &result, error)) return false;
    vr_db_result_free(result);
    return command(transaction, pause_render_executions_sql, 1, parameters, error);
}

static bool stop_task_locked(vr_db_transaction *transaction,
                             const char *task_id, bool bulk,
                             bool *changed, vr_error *error) {
    char status[32];
    char stopped[32];
    char owner[32];
    bool allowed;
    *changed = false;
    if (!read_task_state(transaction, task_id, status, stopped, owner, error)) return false;
    if (strcmp(status, "CANCELED") == 0 && stopped[0] != '\0') return true;
    allowed = task_stoppable(status);
    if (!allowed && bulk && strcmp(status, "FAILED") == 0) {
        if (!task_has_live_failed_work(transaction, task_id, &allowed, error)) return false;
    }
    if (!allowed || stopped[0] != '\0') {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V2 task cannot be stopped in its current state");
        return false;
    }
    if (!task_control_fence(transaction, task_id, error) ||
        !stop_historical_runs(transaction, task_id, owner, error)) return false;
    bool flow_found = false;
    char workflow_id[37];
    char flow_state[16];
    char stage[24];
    if (!control_flow(transaction, task_id, &flow_found, workflow_id,
                      flow_state, stage, error)) return false;
    if (flow_found) {
        if (!stop_remote_render(transaction, workflow_id, error) ||
            !command(transaction, queue_subtitle_jobs_sql, 1,
                     (const char *const[]){workflow_id}, error) ||
            !command(transaction, pause_workflow_sql, 1,
                     (const char *const[]){workflow_id}, error) ||
            !insert_event(transaction, insert_event_from_status_sql,
                          workflow_id, status, error)) return false;
    }
    if (!command(transaction, stop_task_sql, 2,
                 (const char *const[]){status, task_id}, error)) return false;
    *changed = true;
    return true;
}

static bool resume_task_locked(vr_db_transaction *transaction,
                               const char *task_id, vr_error *error) {
    char status[32];
    char stopped[32];
    char owner[32];
    if (!read_task_state(transaction, task_id, status, stopped, owner, error)) return false;
    if (strcmp(status, "CANCELED") != 0 || stopped[0] == '\0') {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "V2 task was not stopped by task controls");
        return false;
    }
    if (!task_control_fence(transaction, task_id, error) ||
        !legacy_control_fence(transaction, task_id, owner, error)) return false;
    bool flow_found = false;
    char workflow_id[37];
    char flow_state[16];
    char stage[24];
    if (!control_flow(transaction, task_id, &flow_found, workflow_id,
                      flow_state, stage, error)) return false;
    if (flow_found) {
        if (strcmp(flow_state, "paused") != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "native workflow is not paused");
            return false;
        }
        if (strcmp(stopped, "FAILED") == 0) {
            if (strcmp(stage, "download") == 0) strcpy(stopped, "CREATED");
            else if (strcmp(stage, "subtitle") == 0) strcpy(stopped, "DOWNLOADED");
            else if (strcmp(stage, "render") == 0) strcpy(stopped, "SUBTITLE_READY");
            else if (strcmp(stage, "dubbing") == 0) strcpy(stopped, "RENDERED");
            else {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "failed task has no reversible paused stage");
                return false;
            }
        }
        if (!command(transaction, resume_workflow_sql, 1,
                     (const char *const[]){workflow_id}, error) ||
            !insert_event(transaction, insert_event_restored_sql,
                          workflow_id, stopped, error)) return false;
    } else {
        char blockers[512];
        if (!vr_task_ownership_blockers(transaction, task_id, blockers,
                                        sizeof(blockers), error)) return false;
        if (blockers[0] != '\0') {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "stopped task has unsettled historical work; reconcile before resuming");
            return false;
        }
    }
    return command(transaction, resume_task_sql, 2,
                   (const char *const[]){stopped, task_id}, error);
}

int vr_task_control(vr_db_pool *database, const char *task_id, bool stop,
                    vr_error *error) {
    vr_db_transaction *transaction = NULL;
    bool okay;
    bool changed = false;
    if (database == NULL || task_id == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "task control requires a database and task ID");
        return 400;
    }
    vr_error_clear(error);
    if (!uuid_valid(task_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid UUID");
        return 400;
    }
    if (!vr_db_transaction_begin(database, &transaction, error))
        return error_status(error);
    if (!lock_task(transaction, task_id, error)) goto rollback;
    if (!command(transaction, lock_ledgers_sql, 0, NULL, error)) {
        if (error->code == VR_ERROR_LOCK_BUSY)
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another worker is updating task control ledgers; retry");
        goto rollback;
    }
    okay = stop ? stop_task_locked(transaction, task_id, false, &changed, error)
                : resume_task_locked(transaction, task_id, error);
    if (!okay) goto rollback;
    if (!vr_db_transaction_commit(transaction, error)) return error_status(error);
    vr_error_clear(error);
    return 200;
rollback:
    vr_db_transaction_rollback(transaction);
    return error_status(error);
}

/* Native dubbing control targets the exact workflow selected by the
 * original job visibility query. Do not substitute task-wide legacy stop
 * (which writes stopped_status and checks additional historical ledgers).
 * Cancel with an irreversible sibling publish requires the full native
 * receipt/batch reconciler; this scoped adapter refuses without mutation. */
int vr_dubbing_job_control(vr_db_pool *database,const char *task_id,
                            const char *job_id,const char *action,vr_error *error) {
    static const char cancel_render_sql[]=
        "UPDATE render_executions e SET state='canceled',"
        " lease_until=CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END,"
        " error_message='workflow canceled',finished_at=now(),updated_at=now()"
        " FROM operation_inbox j,pipeline_runs w,tasks t"
        " WHERE e.runtime_engine='rust-v2' AND e.workflow_id=$1::uuid"
        " AND e.state IN ('queued','running','uploading','paused')"
        " AND j.id=e.job_id AND j.runtime_engine='rust-v2'"
        " AND j.stage IN ('render','dubbing') AND j.status='awaiting'"
        " AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id"
        " AND j.external_ticket=e.id::text"
        " AND w.id=e.workflow_id AND w.engine='rust-v2' AND w.task_id=e.task_id"
        " AND t.id=e.task_id AND t.runtime_owner='rust'";
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    char flow[37],flow_task[37];
    const char *state,*stage,*flow_state;
    bool pause=false,blocked=false;
    int status=500;
    if (!database || !task_id || !job_id || !action || !error) return 500;
    vr_error_clear(error);
    if (!vr_db_query_params(database,
        "SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
        " OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142"
        " THEN false ELSE true END FROM tasks t WHERE id=$1::uuid"
        " AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id))",
        1,(const char *const[]){task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 task not found");goto done;
    }
    if (!read_boolean(row,&blocked) || !blocked) goto done;
    vr_db_result_free(row);row=NULL;
    pause=!strcmp(action,"pause");
    if (!pause && strcmp(action,"cancel")) {
        status=400;vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"YouDub control action must be pause or cancel");goto done;
    }
    if (!vr_db_query_params(database,
        "SELECT j.state,w.id::text,w.current_stage,w.state FROM vr2_jobs j JOIN vr2_workflows w ON j.workflow_id=w.id"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.stage='dubbing'",
        2,(const char *const[]){job_id,task_id},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"V2 dubbing job missing");goto done;
    }
    state=vr_db_result_value(row,0U,0U,NULL);
    stage=vr_db_result_value(row,0U,2U,NULL);
    flow_state=vr_db_result_value(row,0U,3U,NULL);
    if (!state || !stage || !flow_state || !value_copy(row,0U,1U,flow,sizeof(flow))) goto done;
    if (strcmp(stage,"dubbing") || strcmp(flow_state,"running") ||
        (strcmp(state,"pending") && strcmp(state,"running") && strcmp(state,"awaiting"))) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"YouDub stage is not currently controllable");goto done;
    }
    vr_db_result_free(row);row=NULL;
    /* Match Scheduler pause/cancel: peek actual flow owner, Task lock,
     * native-batch parent fence, then workflow row lock/state recheck. */
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT task_id::text FROM vr2_workflows WHERE id=$1::uuid",
        1,(const char *const[]){flow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow not found");goto done;
    }
    if (!value_copy(row,0U,0U,flow_task,sizeof(flow_task))) goto done;
    vr_db_result_free(row);row=NULL;
    if (!lock_task(tx,flow_task,error)) goto done;
    if (!query_one(tx,
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1::uuid"
        " AND external_ticket LIKE 'native-batch:%' AND state IN ('awaiting','unknown'))",
        1,(const char *const[]){flow},&row,error) || !read_boolean(row,&blocked)) goto done;
    if (blocked) {
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"native batch publication already admitted; verify individual target receipts");goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!query_one(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",
                   1,(const char *const[]){flow},&row,error)) goto done;
    state=vr_db_result_value(row,0U,0U,NULL);
    if (!state) goto done;
    if (strcmp(state,"running") && strcmp(state,"paused")) {
        status=409;
        vr_error_set(error,VR_ERROR_CONFLICT,pause?"cannot pause workflow in state %s":"cannot cancel %s workflow",state);
        goto done;
    }
    vr_db_result_free(row);row=NULL;
    if (!pause) {
        if (!vr_db_transaction_query(tx,
            "SELECT id::text FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='publish'"
            " AND state IN ('running','awaiting') FOR UPDATE",
            1,(const char *const[]){flow},&row,error)) goto done;
        if (vr_db_result_rows(row)) {
            char risky[37];
            if (!value_copy(row,0U,0U,risky,sizeof(risky))) goto done;
            vr_db_result_free(row);row=NULL;
            if (!command(tx,"UPDATE vr2_jobs SET state='unknown',lease_token=NULL,lease_until=NULL,"
                " last_error='canceled during external publish: verify platform result',updated_at=now() WHERE id=$1::uuid",
                1,(const char *const[]){risky},error)) goto done;
            if (!vr_publish_cancel_mark_uncertain(tx,flow,error)) {
                if (error->code==VR_ERROR_CONFLICT) status=409;
                goto done;
            }
            if (!command(tx,"UPDATE vr2_workflows SET state='unknown',last_error='external publish outcome uncertain',updated_at=now() WHERE id=$1::uuid",
                1,(const char *const[]){flow},error) ||
                !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.cancel_publish_unknown','{}'::jsonb)",
                2,(const char *const[]){flow,risky},error)) goto done;
            /* Original uncertain publication returns the same canceled DTO,
             * but it deliberately skips ordinary remote/subtitle/task cancel. */
            goto commit_control;
        }
        vr_db_result_free(row);row=NULL;
    }
    if (!command(tx,render_jobs_lock_sql,1,(const char *const[]){flow},error) ||
        !command(tx,pause?pause_render_executions_sql:cancel_render_sql,1,(const char *const[]){flow},error)) goto done;
    if (pause) {
        if (!command(tx,queue_subtitle_jobs_sql,1,(const char *const[]){flow},error) ||
            !command(tx,pause_workflow_sql,1,(const char *const[]){flow},error)) goto done;
    } else {
        if (!command(tx,"UPDATE subtitle_jobs s SET status='failed',error_message='workflow canceled',lease_owner=NULL,"
            " lease_until=NULL,updated_at=now() FROM vr2_jobs j WHERE j.workflow_id=$1::uuid AND j.stage='subtitle'"
            " AND s.id=j.id AND s.operation_key=j.operation_key AND s.status::text IN ('queued','running')",
            1,(const char *const[]){flow},error) ||
            !command(tx,"UPDATE vr2_jobs SET state='canceled',lease_token=NULL,lease_until=NULL,updated_at=now()"
            " WHERE workflow_id=$1::uuid AND state IN ('pending','running','awaiting')",
            1,(const char *const[]){flow},error) ||
            !command(tx,"UPDATE tasks SET status='canceled'::task_status,stopped_status=NULL,updated_at=now()"
            " WHERE id=$1::uuid AND status<>'published'::task_status",
            1,(const char *const[]){flow_task},error) ||
            !command(tx,"UPDATE vr2_workflows SET state='canceled',updated_at=now() WHERE id=$1::uuid",
            1,(const char *const[]){flow},error)) goto done;
    }
    if (!command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,NULL,$2,'{}'::jsonb)",
        2,(const char *const[]){flow,pause?"workflow.paused":"workflow.canceled"},error)) goto done;
commit_control:
    if (!vr_db_transaction_commit(tx,error)) {tx=NULL;goto done;}
    tx=NULL;
    /* Scheduler::pause/cancel commit first, then read actual WorkflowInfo.
     * Keep safe 500 on corrupt timestamps instead of reproducing a panic. */
    if (!vr_db_query_params(database,
        "SELECT CASE WHEN created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
        " OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142"
        " THEN false ELSE true END FROM vr2_workflows WHERE id=$1::uuid",
        1,(const char *const[]){flow},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {
        status=404;vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow %s",flow);goto done;
    }
    if (!read_boolean(row,&blocked) || !blocked) goto done;
    status=200;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

int vr_task_control_bulk(vr_db_pool *database, bool stop,
                         size_t *matched_count, size_t *changed_count,
                         vr_error *error) {
    static const char bulk_stop_sql[] =
        "SELECT t.id::text FROM tasks t WHERE ("
        "t.status::text IN ('created','ingested','downloaded','audio_extracted',"
        "'asr_done','translated','subtitle_ready','rendered','ready_for_review','approved')"
        " OR (t.status::text='failed' AND ("
        "EXISTS(SELECT 1 FROM subtitle_jobs j WHERE j.task_id=t.id"
        " AND j.status::text IN ('queued','running'))"
        " OR EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=t.id"
        " AND j.status::text IN ('queued','running'))"
        " OR EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.task_id=t.id AND w.task_id=t.id"
        " AND w.state IN ('running','paused') AND w.current_stage=j.stage"
        " AND w.generation=j.generation"
        " AND j.stage IN ('download','subtitle','render','dubbing')"
        " AND j.state IN ('pending','running','awaiting')))))"
        " ORDER BY t.id LIMIT 1001 FOR UPDATE OF t";
    static const char bulk_resume_sql[] =
        "SELECT t.id::text FROM tasks t WHERE t.status::text='canceled'"
        " AND t.stopped_status IS NOT NULL"
        " ORDER BY t.id LIMIT 1001 FOR UPDATE OF t";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char task_ids[1001][37];
    size_t selected_count = 0U;
    size_t completed_count = 0U;
    const char *sql = stop ? bulk_stop_sql : bulk_resume_sql;
    int status;

    if (database == NULL || matched_count == NULL || changed_count == NULL ||
        error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "bulk task control requires a database and result counts");
        return 400;
    }
    *matched_count = 0U;
    *changed_count = 0U;
    vr_error_clear(error);
    if (!vr_db_transaction_begin(database, &transaction, error))
        return error_status(error);
    if (!vr_db_transaction_query(transaction, sql, 0, NULL, &result, error))
        goto rollback;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_columns(result) < 1U) {
        vr_db_result_free(result);
        result = NULL;
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "bulk task selection returned an unexpected result");
        goto rollback;
    }
    selected_count = vr_db_result_rows(result);
    if (selected_count > 1001U) {
        vr_db_result_free(result);
        result = NULL;
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "bulk task selection exceeded its SQL limit");
        goto rollback;
    }
    for (size_t index = 0U; index < selected_count; ++index) {
        if (!value_copy(result, index, 0U, task_ids[index], sizeof(task_ids[index])) ||
            !uuid_valid(task_ids[index])) {
            vr_db_result_free(result);
            result = NULL;
            vr_error_set(error, VR_ERROR_INTERNAL,
                         "bulk task selection returned an invalid task ID");
            goto rollback;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    if (selected_count > 1000U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "more than 1000 V2 tasks selected; split the operation");
        goto rollback;
    }
    if (selected_count > 0U && !command(transaction, lock_ledgers_sql, 0,
                                         NULL, error)) {
        if (error->code == VR_ERROR_LOCK_BUSY)
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "another worker is updating task control ledgers; retry");
        goto rollback;
    }
    for (size_t index = 0U; index < selected_count; ++index) {
        bool task_changed = false;
        vr_error_clear(error);
        const bool okay = stop
            ? stop_task_locked(transaction, task_ids[index], true,
                               &task_changed, error)
            : resume_task_locked(transaction, task_ids[index], error);
        if (!okay) {
            if (error->code == VR_ERROR_CONFLICT) {
                vr_error_clear(error);
                continue;
            }
            goto rollback;
        }
        if (!stop || task_changed) completed_count++;
    }
    if (!vr_db_transaction_commit(transaction, error))
        return error_status(error);
    *matched_count = selected_count;
    *changed_count = completed_count;
    vr_error_clear(error);
    return 200;

rollback:
    if (result != NULL) vr_db_result_free(result);
    status = error_status(error);
    vr_db_transaction_rollback(transaction);
    return status;
}
