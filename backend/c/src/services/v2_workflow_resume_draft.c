#include "videoroll/v2_workflow_resume_draft.h"
#include "videoroll/v2_workflow_read.h"

#include <stdlib.h>
#include <string.h>

#define SNAPSHOT_MAX (4U * 1024U * 1024U)

/* TU-private one-use request owner; no minting or registration path. */
struct vr_v2_workflow_resume_owner {
    vr_db_pool *db;
    const atomic_bool *cancel;
    char workflow_id[37], system_id[32], marker[128];
    char attempted_task[37], attempted_event[37], original_status[128];
    bool private_db, sole_client, used, attempt_active, commit_acknowledged;
    char *original_row;
};
static vr_v2_workflow_resume_owner *registered = NULL;

static bool canonicalize_uuid(const char *input, char out[37]) {
    if (input == NULL || strlen(input) != 36U) return false;
    for (size_t i = 0U; i < 36U; ++i) {
        char ch = input[i];
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (ch != '-') return false;
        } else if (ch >= 'A' && ch <= 'F') {
            ch = (char)(ch + ('a' - 'A'));
        } else if (!((ch >= 'a' && ch <= 'f') || (ch >= '0' && ch <= '9'))) {
            return false;
        }
        out[i] = ch;
    }
    out[36] = '\0';
    return true;
}

static bool authorized(vr_db_pool *db, const vr_v2_workflow_resume_owner *owner,
                       const char *id, const atomic_bool *cancel) {
    return owner != NULL && owner == registered && db != NULL && owner->db == db &&
           cancel != NULL && owner->cancel == cancel && !atomic_load(cancel) &&
           owner->private_db && owner->sole_client &&
           memchr(owner->workflow_id, 0, sizeof(owner->workflow_id)) &&
           strcmp(owner->workflow_id, id) == 0 &&
           memchr(owner->system_id, 0, sizeof(owner->system_id)) && owner->system_id[0] &&
           memchr(owner->marker, 0, sizeof(owner->marker)) && owner->marker[0];
}

static bool one_column(const vr_db_result *row) {
    return vr_db_result_type(row) == VR_DB_RESULT_ROWS &&
           vr_db_result_columns(row) == 1U;
}
static bool affected(const vr_db_result *row, unsigned long *count) {
    return vr_db_result_type(row) == VR_DB_RESULT_COMMAND &&
           vr_db_result_affected_rows(row, count);
}
static bool command(vr_db_transaction *tx, const char *sql, vr_error *error) {
    vr_db_result *row = NULL;
    bool ok = vr_db_transaction_query(tx, sql, 0, NULL, &row, error) &&
              vr_db_result_type(row) == VR_DB_RESULT_COMMAND;
    vr_db_result_free(row);
    return ok;
}
static bool predicate(vr_db_transaction *tx, const char *sql, int n,
                      const char *const *params, vr_error *error) {
    vr_db_result *row = NULL;
    bool ok = vr_db_transaction_query(tx, sql, n, params, &row, error);
    const char *value = ok && one_column(row) && vr_db_result_rows(row) == 1U
        ? vr_db_result_value(row, 0U, 0U, NULL) : NULL;
    ok = value != NULL && strcmp(value, "t") == 0;
    vr_db_result_free(row);
    return ok;
}
static bool identity(vr_db_transaction *tx, const vr_v2_workflow_resume_owner *owner,
                     vr_error *error) {
    return predicate(tx,
        "SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b221.synthetic.workflow_resume' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity"
        " WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid())",
        2, (const char *const[]){owner->system_id,owner->marker}, error);
}
static bool begin(vr_db_pool *db, vr_db_transaction **tx,
                  const vr_v2_workflow_resume_owner *owner, const char *id,
                  const atomic_bool *cancel, bool read_only, vr_error *error) {
    return authorized(db,owner,id,cancel) && vr_db_transaction_begin(db,tx,error) &&
           (!read_only || command(*tx,"SET TRANSACTION READ ONLY",error)) &&
           command(*tx,"SET LOCAL statement_timeout='1000ms'",error) &&
           command(*tx,"SET LOCAL lock_timeout='250ms'",error) &&
           identity(*tx,owner,error) && authorized(db,owner,id,cancel);
}
/* The existing reader owns its independent pool transaction. Fence the
 * qualified, sole private connection immediately before and after it. */
static bool read_fence(vr_db_pool *db, const vr_v2_workflow_resume_owner *owner,
                       const char *id, const atomic_bool *cancel, vr_error *error) {
    vr_db_transaction *tx = NULL;
    bool ok = begin(db,&tx,owner,id,cancel,true,error);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    return ok && authorized(db,owner,id,cancel);
}

unsigned int vr_v2_workflow_resume_draft(
    vr_db_pool *db, vr_v2_workflow_resume_owner *owner,
    const char *workflow_id, const atomic_bool *cancel,
    vr_v2_workflow_resume_outcome *outcome, char **response,
    size_t *response_length, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    char id[37], task_id[37], event_id[37], original_status[128];
    char *snapshot = NULL, *prepared = NULL;
    size_t snapshot_len = 0U, prepared_len = 0U, len = 0U;
    const char *value;
    unsigned long changed = 0UL;
    unsigned int status = 500U;

    if (error == NULL) return 500U;
    if (outcome == NULL || *outcome != VR_V2_RESUME_HELD || response == NULL ||
        *response != NULL || response_length == NULL || *response_length != 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "workflow resume output is not empty");
        return 400U;
    }
    vr_error_clear(error);
    if (!canonicalize_uuid(workflow_id,id)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid workflow UUID");
        return 400U;
    }
    if (!authorized(db,owner,id,cancel) || owner->used || owner->attempt_active ||
        owner->original_row != NULL) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"native workflow resume authority is held");
        return 501U;
    }
    owner->used = true;
    *outcome = VR_V2_RESUME_NOT_COMMITTED;
    if (!begin(db,&tx,owner,id,cancel,false,error)) goto held;

    /* Original Scheduler::resume: peek owner, task lock, guarded UPDATE.
     * Do not acquire a workflow lock first or touch legacy task/other ledgers. */
    if (!vr_db_transaction_query(tx,
            "SELECT task_id::text FROM vr2_workflows WHERE id=$1::uuid",
            1,(const char *const[]){id},&row,error)) goto done;
    if (!one_column(row)) goto invalid_db;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow not found");
        status = 404U;
        goto done;
    }
    if (vr_db_result_rows(row) != 1U ||
        !canonicalize_uuid(vr_db_result_value(row,0U,0U,NULL),task_id)) goto invalid_db;
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(tx,
            "SELECT upper(status::text) FROM tasks WHERE id=$1::uuid FOR UPDATE",
            1,(const char *const[]){task_id},&row,error)) goto done;
    if (!one_column(row) || vr_db_result_rows(row) != 1U ||
        (value = vr_db_result_value(row,0U,0U,&len)) == NULL ||
        len == 0U || len >= sizeof(original_status)) goto invalid_db;
    memcpy(original_status,value,len+1U);
    if (strcmp(original_status,"CANCELED") == 0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"task is stopped in legacy state");
        status = 409U;
        goto done;
    }
    vr_db_result_free(row); row = NULL;

    /* Private verification snapshot only; no extra write or workflow lock.
     * Compare the entire physical row excluding precisely the two columns
     * changed by Rust, including original engine/name/error/request JSON. */
    if (!vr_db_transaction_query(tx,
            "SELECT CASE WHEN octet_length((to_jsonb(p)-'state'-'updated_at')::text)<=4194304"
            " THEN (to_jsonb(p)-'state'-'updated_at')::text END,gen_random_uuid()::text"
            " FROM pipeline_runs p WHERE p.id=$1::uuid AND p.task_id=$2::uuid AND p.engine='rust-v2'",
            2,(const char *const[]){id,task_id},&row,error)) goto done;
    if (vr_db_result_rows(row) != 1U || vr_db_result_columns(row) != 2U ||
        (value = vr_db_result_value(row,0U,0U,&snapshot_len)) == NULL ||
        snapshot_len == 0U || snapshot_len > SNAPSHOT_MAX ||
        !canonicalize_uuid(vr_db_result_value(row,0U,1U,NULL),event_id)) goto held;
    snapshot = malloc(snapshot_len+1U);
    if (snapshot == NULL) goto held;
    memcpy(snapshot,value,snapshot_len+1U);
    vr_db_result_free(row); row = NULL;
    if (!identity(tx,owner,error) || !authorized(db,owner,id,cancel)) goto held;

    /* Retain exact UUIDs, old task status and row BEFORE dispatch. The DB
     * wrapper rollback is void; no mutation failure, even zero affected,
     * can claim acknowledged rollback/no effect. */
    memcpy(owner->attempted_task,task_id,sizeof(task_id));
    memcpy(owner->attempted_event,event_id,sizeof(event_id));
    memcpy(owner->original_status,original_status,strlen(original_status)+1U);
    owner->original_row = snapshot; snapshot = NULL;
    owner->attempt_active = true;
    *outcome = VR_V2_RESUME_WRITE_ROLLBACK_UNCONFIRMED;
    if (!vr_db_transaction_query(tx,
            "UPDATE vr2_workflows SET state='running',updated_at=now() WHERE id=$1::uuid AND state='paused'",
            1,(const char *const[]){id},&row,error) ||
        !affected(row,&changed) || changed != 1UL) goto held;
    vr_db_result_free(row); row = NULL;
    if (!authorized(db,owner,id,cancel) || !identity(tx,owner,error)) goto held;
    if (!vr_db_transaction_query(tx,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " VALUES($2::uuid,$1::uuid,NULL,'workflow.resumed','{}'::jsonb)",
            2,(const char *const[]){id,event_id},&row,error) ||
        !affected(row,&changed) || changed != 1UL) goto held;
    vr_db_result_free(row); row = NULL;
    if (!predicate(tx,
            "SELECT EXISTS(SELECT 1 FROM pipeline_runs p WHERE p.id=$1::uuid AND p.task_id=$2::uuid"
            " AND p.engine='rust-v2' AND p.state='running' AND p.updated_at=now()"
            " AND to_jsonb(p)-'state'-'updated_at'=$3::jsonb)"
            " AND EXISTS(SELECT 1 FROM tasks WHERE id=$2::uuid AND upper(status::text)=$4)"
            " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$5::uuid AND workflow_id=$1::uuid"
            " AND job_id IS NULL AND kind='workflow.resumed' AND details='{}'::jsonb)",
            5,(const char *const[]){id,task_id,owner->original_row,owner->original_status,event_id},error) ||
        !identity(tx,owner,error) || !authorized(db,owner,id,cancel)) goto held;

    *outcome = VR_V2_RESUME_COMMIT_UNKNOWN;
    if (!vr_db_transaction_commit(tx,error)) {
        tx = NULL;
        goto held;
    }
    tx = NULL;
    owner->commit_acknowledged = true;
    *outcome = VR_V2_RESUME_COMMITTED_READBACK_HELD;
    if (!read_fence(db,owner,id,cancel,error)) goto held;
    status = vr_v2_workflow_read(db,id,true,&prepared,&prepared_len,error);
    /* Fence regardless of read status; use a separate local error so the
     * read's typed failure isn't accidentally cleared. */
    vr_error fence_error;
    if (!read_fence(db,owner,id,cancel,&fence_error)) goto held;
    if (status == 200U && prepared != NULL && prepared_len != 0U) {
        *response = prepared; prepared = NULL;
        *response_length = prepared_len;
        *outcome = VR_V2_RESUME_COMMITTED;
        owner->attempt_active = false;
        free(owner->original_row); owner->original_row = NULL;
        vr_error_clear(error);
    } else if (status == 404U) {
        vr_error_set(error,VR_ERROR_NOT_FOUND,"workflow %s",id);
    } else if (status == 200U) goto held;
    goto done;

invalid_db:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid native workflow resume database result");
    goto done;
held:
    status = 503U;
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"native workflow resume held; inspect retained outcome");
done:
    vr_db_result_free(row);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    free(snapshot);
    free(prepared);
    return status;
}
