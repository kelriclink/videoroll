#define _POSIX_C_SOURCE 200809L

#include "videoroll/render_management.h"
#include "videoroll/bilibili_worker_observed_draft.h"
#include "bilibili_native_authority.h"
#include "publish_batch_reconcile_internal.h"
#include "render_receipt.h"

#include "videoroll/download_runtime.h"
#include "download_queue.h"
#include "videoroll/worker_policy.h"
#include "videoroll/native_subtitle_lease.h"
#include "dubbing_worker.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_WORKER_FAILURE_ERROR_LIMIT 8192U
#define VR_WORKER_FAILURE_DETAIL_LIMIT 1000U

static void failure_hex(const unsigned char *bytes, size_t length, char *output) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    for (index = 0U; index < length; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[length * 2U] = '\0';
}

static bool failure_cell_copy(const vr_db_result *result, size_t row,
                              size_t column, char *output,
                              size_t output_capacity, bool nullable,
                              bool *is_null) {
    const char *value;
    size_t length = 0U;
    if (result == NULL || output == NULL || output_capacity == 0U ||
        is_null == NULL || row >= vr_db_result_rows(result) ||
        column >= vr_db_result_columns(result)) {
        return false;
    }
    *is_null = vr_db_result_is_null(result, row, column);
    if (*is_null) {
        if (!nullable) return false;
        output[0] = '\0';
        return true;
    }
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length >= output_capacity) return false;
    memcpy(output, value, length);
    output[length] = '\0';
    return true;
}

static bool failure_tx_command(vr_db_transaction *transaction,
                               const char *sql, int parameter_count,
                               const char *const parameters[],
                               bool require_one) {
    vr_db_result *result = NULL;
    unsigned long affected = 0UL;
    bool succeeded = false;
    vr_error error;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, &error)) {
        goto done;
    }
    if (!vr_db_result_affected_rows(result, &affected) ||
        (require_one && affected != 1UL)) {
        goto done;
    }
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool failure_tx_boolean(vr_db_transaction *transaction,
                               const char *sql, int parameter_count,
                               const char *const parameters[], bool *value) {
    vr_db_result *result = NULL;
    const char *raw;
    bool succeeded = false;
    vr_error error;
    if (value == NULL ||
        !vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, &error) ||
        vr_db_result_rows(result) != 1U) {
        goto done;
    }
    raw = vr_db_result_value(result, 0U, 0U, NULL);
    if (raw == NULL) goto done;
    if (strcmp(raw, "t") == 0 || strcmp(raw, "true") == 0) {
        *value = true;
    } else if (strcmp(raw, "f") == 0 || strcmp(raw, "false") == 0) {
        *value = false;
    } else {
        goto done;
    }
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool failure_copy_json(const vr_db_result *result,
                              char **json, size_t *json_length) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (result == NULL || json == NULL || json_length == NULL ||
        vr_db_result_rows(result) != 1U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > 4U * 1024U * 1024U) return false;
    copy = malloc(length + 1U);
    if (copy == NULL) return false;
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool failure_normalize(const char *value, size_t length,
                              char **normalized, size_t *normalized_length) {
    char *output;
    size_t used = 0U;
    bool have_character = false;
    bool pending_space = false;
    int32_t cursor = 0;
    int32_t limit;
    if (value == NULL || normalized == NULL || normalized_length == NULL ||
        length > (size_t)INT32_MAX) {
        return false;
    }
    output = malloc(length + 1U);
    if (output == NULL) return false;
    limit = (int32_t)length;
    while (cursor < limit) {
        int32_t start = cursor;
        UChar32 character;
        U8_NEXT((const uint8_t *)value, cursor, limit, character);
        if (character < 0) {
            free(output);
            return false;
        }
        if (u_isUWhiteSpace(character)) {
            if (have_character) pending_space = true;
            continue;
        }
        if (pending_space) output[used++] = ' ';
        memcpy(output + used, value + start, (size_t)(cursor - start));
        used += (size_t)(cursor - start);
        have_character = true;
        pending_space = false;
    }
    output[used] = '\0';
    *normalized = output;
    *normalized_length = used;
    return true;
}

static bool failure_record_queue_error(vr_db_transaction *transaction,
                                       const char *task_id,
                                       const char *stage,
                                       const char *error,
                                       size_t error_length, bool *triggered) {
    static const char record_sql[] =
        "WITH clock AS (SELECT extract(epoch FROM clock_timestamp())::bigint AS now),"
        " current AS (SELECT COALESCE((SELECT value_json FROM app_settings"
        " WHERE key='workflow.global_pause'),jsonb_build_object('paused',false)) AS value),"
        " active AS (SELECT current.value,clock.now FROM current CROSS JOIN clock"
        " WHERE COALESCE(current.value->'paused'='true'::jsonb,false)=false),"
        " filtered AS (SELECT active.value,active.now,COALESCE(("
        "  SELECT jsonb_agg(sample.value ORDER BY sample.ordinality)"
        "  FROM jsonb_array_elements(CASE WHEN jsonb_typeof(active.value->'samples')='array'"
        "       THEN active.value->'samples' ELSE '[]'::jsonb END)"
        "       WITH ORDINALITY AS sample(value,ordinality)"
        "  WHERE (CASE WHEN jsonb_typeof(sample.value->'at')='number'"
        "                   AND (sample.value->>'at') ~ '^-?[0-9]+$'"
        "              THEN (sample.value->>'at')::numeric ELSE NULL::numeric END)"
        "              BETWEEN active.now-300 AND active.now"
        "    AND NOT COALESCE((sample.value->'stage'=to_jsonb($2::text) AND"
        "             sample.value->'fingerprint'=to_jsonb($3::text) AND"
        "             sample.value->'task'=to_jsonb($1::text)),false)"
        " ),'[]'::jsonb) AS samples FROM active),"
        " counted AS (SELECT filtered.value,filtered.now,filtered.samples,"
        "   (SELECT count(*) FROM jsonb_array_elements(filtered.samples) AS item(value)"
        "    WHERE item.value->'stage'=to_jsonb($2::text) AND item.value->'fingerprint'=to_jsonb($3::text))+1 AS count,"
        "   filtered.samples || jsonb_build_array(jsonb_build_object('stage',$2::text,"
        "      'fingerprint',$3::text,'task',$1::text,'at',filtered.now)) AS all_samples"
        " FROM filtered),"
        " next_value AS (SELECT CASE WHEN counted.count>=3 THEN"
        "   jsonb_build_object('paused',true,'source','repeated_error','stage',$2::text,"
        "     'count',counted.count,'window_seconds',300,'triggered_at',counted.now)"
        " ELSE jsonb_build_object('paused',false,'samples',COALESCE(("
        "   SELECT jsonb_agg(sample.value ORDER BY sample.ordinality)"
        "   FROM jsonb_array_elements(counted.all_samples)"
        "        WITH ORDINALITY AS sample(value,ordinality)"
        "   WHERE sample.ordinality>jsonb_array_length(counted.all_samples)-256"
        " ),'[]'::jsonb)) END AS value_json FROM counted)"
        " INSERT INTO app_settings(key,value_json,version)"
        " SELECT 'workflow.global_pause',next_value.value_json,1 FROM next_value"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,"
        " version=app_settings.version+1,updated_at=now()"
        " RETURNING value_json->'paused'='true'::jsonb";
    unsigned char digest[32];
    char fingerprint[65];
    char *normalized = NULL;
    size_t normalized_length = 0U;
    vr_db_result *result = NULL;
    vr_error db_error;
    bool succeeded = false;
    const char *parameters[3];
    if (triggered != NULL) *triggered = false;
    if (!failure_normalize(error, error_length, &normalized, &normalized_length)) {
        goto done;
    }
    if (normalized_length == 0U) {
        succeeded = true;
        goto done;
    }
    if (!vr_crypto_sha256((const unsigned char *)normalized, normalized_length, digest))
        goto done;
    failure_hex(digest, sizeof(digest), fingerprint);
    parameters[0] = task_id;
    parameters[1] = stage;
    parameters[2] = fingerprint;
    if (!vr_db_transaction_query(transaction, record_sql, 3, parameters,
                                 &result, &db_error)) {
        goto done;
    }
    /* A pre-existing pause intentionally suppresses new samples. */
    succeeded = vr_db_result_rows(result) <= 1U;
    if (succeeded && triggered != NULL && vr_db_result_rows(result) == 1U) {
        const char *value = vr_db_result_value(result,0,0,NULL);
        succeeded = value != NULL && (strcmp(value,"t")==0 || strcmp(value,"f")==0);
        if (succeeded) *triggered = strcmp(value,"t")==0;
    }
done:
    vr_crypto_clear(digest, sizeof(digest));
    free(normalized);
    vr_db_result_free(result);
    return succeeded;
}


/* Scoped native download settlement. The retry decision belongs to the durable
 * scheduler, not to the synchronous API's terminal error receipt. */
static bool download_settlement_command(vr_db_transaction *tx, const char *sql,
                                        int count, const char *const params[],
                                        bool require_one, vr_error *error) {
    vr_db_result *result = NULL;
    unsigned long affected = 0;
    if (!vr_db_transaction_query(tx, sql, count, params, &result, error)) return false;
    bool okay = vr_db_result_affected_rows(result, &affected) &&
        (!require_one || affected == 1UL);
    vr_db_result_free(result);
    if (!okay) vr_error_set(error, VR_ERROR_CONFLICT, "stale stage failure ignored");
    return okay;
}

static bool download_worker_settle(vr_db_pool *database, const vr_download_job_lease *lease,
                                   bool failure, bool outside_scope, const char *message, vr_error *error) {
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    bool okay = false, triggered = false;
    char gen[16], attempt[16], delay[16];
    if (database == NULL || lease == NULL || error == NULL || lease->generation < 1 ||
        (failure && message == NULL) ||
        (outside_scope && (!message || !*message || failure)) ||
        (!failure && !outside_scope && message != NULL && strcmp(message,"upstream connection unavailable") != 0 &&
                                        strcmp(message,"disk space unavailable") != 0)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid download worker settlement");
        return false;
    }
    (void)snprintf(gen,sizeof(gen),"%d",lease->generation);
    const char *p[] = {lease->task_id,lease->workflow_id,lease->job_id,lease->lease_token,gen};
    /* Same admission fence as Rust's fail/record_queue_failure/defer_claim. */
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&row,error))
        goto done;
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid"
        " AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE",1,p,&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto stale;
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid"
        " AND task_id=$1::uuid AND state='running' AND current_stage='download' AND generation=$3::integer FOR UPDATE",
        3,(const char *const[]){lease->task_id,lease->workflow_id,gen},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto stale;
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(tx,"SELECT attempts::text,max_attempts::text FROM vr2_jobs"
        " WHERE task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::integer AND stage='download' AND state='running' AND lease_until>clock_timestamp() FOR UPDATE",
        5,p,&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto stale;
    const char *a=vr_db_result_value(row,0,0,NULL), *m=vr_db_result_value(row,0,1,NULL);
    if (a==NULL || m==NULL) goto stale;
    char *end_a, *end_m;
    long attempts=strtol(a,&end_a,10), max=strtol(m,&end_m,10);
    if (*end_a!='\0' || *end_m!='\0' || attempts<1 || attempts>INT32_MAX || max<1 || max>INT32_MAX) goto stale;
    (void)snprintf(attempt,sizeof(attempt),"%ld",attempts);
    vr_db_result_free(row); row=NULL;
    if (failure) {
        if (!failure_record_queue_error(tx,lease->task_id,"download",message,strlen(message),&triggered)) {
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to record download queue failure"); goto done;
        }
        const bool terminal=attempts>=max && !triggered;
        const char *target=terminal?"failed":"pending";
        const long seconds=triggered?0L:15L*(1L<<(attempts>5?5:attempts));
        (void)snprintf(delay,sizeof(delay),"%ld",seconds);
        if (!download_settlement_command(tx,
            "UPDATE vr2_jobs SET state=$1,last_error=left($2::text,2000),lease_token=NULL,lease_until=NULL,"
            " available_at=now()+($3::bigint*interval '1 second'),updated_at=now(),"
            " finished_at=CASE WHEN $4::boolean THEN now() ELSE NULL END,"
            " attempts=CASE WHEN $6::boolean THEN GREATEST(0,attempts-1) ELSE attempts END"
            " WHERE id=$5::uuid",6,(const char *const[]){target,message,delay,terminal?"true":"false",lease->job_id,triggered?"true":"false"},true,error)) goto done;
        if (terminal &&
            (!download_settlement_command(tx,
                "UPDATE vr2_workflows SET state='failed',last_error=left($1::text,2000),updated_at=now() WHERE id=$2::uuid AND state='running'",
                2,(const char *const[]){message,lease->workflow_id},true,error) ||
             !download_settlement_command(tx,
                "UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',"
                " error_message=left($1::text,1000),updated_at=now() WHERE id=$2::uuid"
                " AND status NOT IN ('published'::task_status,'canceled'::task_status)",
                2,(const char *const[]){message,lease->task_id},false,error))) goto done;
        if (!download_settlement_command(tx,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.failed_attempt',jsonb_build_object("
            " 'stage','download','attempts',$3::integer,'state',$4::text,'auto_paused',$5::boolean,'error',left($6::text,800)))",
            6,(const char *const[]){lease->workflow_id,lease->job_id,attempt,target,triggered?"true":"false",message},true,error)) goto done;
    } else {
        if (!download_settlement_command(tx,
            "UPDATE operation_inbox SET status='pending',lease_token=NULL,lease_owner=NULL,lease_until=NULL,"
            " attempt_count=GREATEST(0,attempt_count-1),available_at=now()+CASE WHEN $2::text IS NULL"
            " THEN interval '0 seconds' ELSE interval '60 seconds' END,"
            " last_error=CASE WHEN $3::boolean THEN last_error ELSE COALESCE($2,last_error) END,updated_at=now() WHERE id=$1::uuid AND runtime_engine='rust-v2'",
            3,(const char *const[]){lease->job_id,message,outside_scope?"true":"false"},true,error) ||
            !download_settlement_command(tx,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3::text,jsonb_build_object('stage','download','reason',$4::text))",
            4,(const char *const[]){lease->workflow_id,lease->job_id,outside_scope?"job.ordinary_scope_deferred":message?"job.infrastructure_deferred":"job.global_paused",message},true,error)) goto done;
        if (message && !outside_scope && !failure_record_queue_error(tx,lease->task_id,"download",message,strlen(message),&triggered)) {
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to record infrastructure deferral"); goto done;
        }
    }
    okay=vr_db_transaction_commit(tx,error);
    tx=NULL;
    goto done;
stale:
    vr_error_set(error,VR_ERROR_CONFLICT,failure?"stale stage failure ignored":"pause lease no longer owned");
done:
    vr_db_result_free(row);
    if (tx!=NULL) vr_db_transaction_rollback(tx);
    return okay;
}

/* Native media stages share the retry budget and the global error circuit. */
static bool native_stage_fail(vr_db_pool *database,const vr_native_stage_lease *lease,
                             const char *stage,const char *message,bool scoped,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false,triggered=false;
    char gen[16],attempt[16],delay[16],task_id[37];
    if (!database||!lease||!error||!message||lease->generation<1||
        !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
        !memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
        !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
        !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
        !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native stage failure");return false;
    }
    (void)snprintf(gen,sizeof(gen),"%d",lease->generation);
    const char *p[]={lease->task_id,lease->workflow_id,lease->job_id,lease->lease_token,gen,
                      lease->operation_key,stage};
    if (!vr_db_transaction_begin(database,&tx,error)||
        !vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&row,error))
        goto done;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id::text FROM tasks WHERE id=$1::uuid"
        " AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE",1,p,&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    const char *canonical=vr_db_result_value(row,0,0,NULL);
    if (!canonical||strlen(canonical)!=36U)goto stale;
    memcpy(task_id,canonical,37U);
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT current_stage<>$4 FROM vr2_workflows WHERE id=$2::uuid"
        " AND task_id=$1::uuid AND state='running' AND generation=$3::integer AND (current_stage=$4"
        " OR ($4='dubbing' AND current_stage IN ('render','publish') AND configuration->'parallel_youdub'='true'::jsonb))"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=$1::uuid AND newer.generation>$3::integer) FOR UPDATE",
        4,(const char *const[]){task_id,lease->workflow_id,gen,stage},&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    const bool independent=!strcmp(vr_db_result_value(row,0,0,NULL),"t");
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT attempts::text,max_attempts::text FROM vr2_jobs WHERE"
        " task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::integer AND stage=$7 AND operation_key=$6 AND state='running'"
        " AND lease_until>clock_timestamp() FOR UPDATE",7,p,&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    const char *a=vr_db_result_value(row,0,0,NULL),*m=vr_db_result_value(row,0,1,NULL);
    if (!a||!m)goto stale;
    char *ae,*me;
    long attempts=strtol(a,&ae,10),max=strtol(m,&me,10);
    if (ae==a||me==m||*ae||*me||attempts<1||attempts>INT32_MAX||max<1||max>INT32_MAX)goto stale;
    snprintf(attempt,sizeof(attempt),"%ld",attempts);
    vr_db_result_free(row);row=NULL;
    /* PostgreSQL can evaluate the first WHERE predicate before waiting on
     * an unrelated FOR UPDATE row lock. Check the clock again after the
     * selected job lock is owned, before any circuit or state mutation. */
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_jobs WHERE"
        " task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::integer AND stage=$7 AND operation_key=$6 AND state='running'"
        " AND lease_until>clock_timestamp()",7,p,&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    vr_db_result_free(row);row=NULL;
    if (!scoped&&!failure_record_queue_error(tx,task_id,stage,message,strlen(message),&triggered)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to record stage queue failure");goto done;
    }
    const bool terminal=attempts>=max&&!triggered;
    const char *target=terminal?"failed":"pending";
    const long seconds=triggered?0L:15L*(1L<<(attempts>5?5:attempts));
    snprintf(delay,sizeof(delay),"%ld",seconds);
    if (!download_settlement_command(tx,
        "UPDATE vr2_jobs SET state=$1,last_error=left($2::text,2000),lease_token=NULL,lease_until=NULL,"
        " available_at=now()+($3::bigint*interval '1 second'),updated_at=now(),"
        " finished_at=CASE WHEN $4::boolean THEN now() ELSE NULL END,"
        " attempts=CASE WHEN $6::boolean THEN GREATEST(0,attempts-1) ELSE attempts END WHERE id=$5::uuid",
        6,(const char *const[]){target,message,delay,terminal?"true":"false",lease->job_id,triggered?"true":"false"},true,error))goto done;
    /* Rust matches operation key, not the possibly stale mirror lease owner
     * or previous status. Also require the mirror's task to match safely. */
    if (!strcmp(stage,"subtitle")&&!download_settlement_command(tx,
        "UPDATE subtitle_jobs SET status=$1,error_message=left($2::text,2000),lease_owner=NULL,"
        " lease_until=NULL,updated_at=now() WHERE id=$3::uuid AND operation_key=$4 AND task_id=$5::uuid",
        5,(const char *const[]){terminal?"failed":"queued",message,lease->job_id,lease->operation_key,task_id},false,error))goto done;
    if (terminal&&!independent&&
        (!download_settlement_command(tx,"UPDATE vr2_workflows SET state='failed',last_error=left($1::text,2000),"
          " updated_at=now() WHERE id=$2::uuid AND state='running'",2,
          (const char *const[]){message,lease->workflow_id},true,error)||
         !download_settlement_command(tx,"UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',"
          " error_message=left($1::text,1000),updated_at=now() WHERE id=$2::uuid"
          " AND status NOT IN ('published'::task_status,'canceled'::task_status)",2,
          (const char *const[]){message,task_id},false,error)))goto done;
    if (!download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),"
        " $1::uuid,$2::uuid,'job.failed_attempt',jsonb_build_object('stage',$7::text,'attempts',$3::integer,"
        " 'state',$4::text,'auto_paused',$5::boolean,'error',left($6::text,800)))",
        7,(const char *const[]){lease->workflow_id,lease->job_id,attempt,target,triggered?"true":"false",message,stage},true,error))goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
stale:
    vr_error_set(error,VR_ERROR_CONFLICT,"stale stage failure ignored");
done:
    vr_db_result_free(row);
    if(tx)vr_db_transaction_rollback(tx);
    return okay;
}

bool vr_native_subtitle_fail(vr_db_pool *db,const vr_native_subtitle_lease *lease,
                             const char *message,vr_error *error) {
    return native_stage_fail(db,lease,"subtitle",message,false,error);
}

bool vr_native_subtitle_scoped_fail(vr_db_pool *db,const vr_native_subtitle_lease *lease,
                                    const char *message,vr_error *error) {
    return native_stage_fail(db,lease,"subtitle",message,true,error);
}

bool vr_native_render_fail(vr_db_pool *db,const vr_native_stage_lease *lease,
                           const char *message,vr_error *error) {
    return native_stage_fail(db,lease,"render",message,false,error);
}

bool vr_native_dubbing_fail(vr_db_pool *db,const vr_native_stage_lease *lease,
                            const char *message,vr_error *error) {
    return native_stage_fail(db,lease,"dubbing",message,false,error);
}

/* Rust Scheduler::defer_claim for local subtitle: no arbitrary error may
 * refund an attempt. The caller owns typed classification and must release
 * any process/HTTP/trace guard before invoking this dormant primitive. */
bool vr_native_subtitle_defer(vr_db_pool *database,const vr_native_subtitle_lease *lease,
                              vr_native_subtitle_defer_reason reason,vr_error *error) {
    const char *message=NULL;
    switch(reason) {
        case VR_SUBTITLE_DEFER_GLOBAL_PAUSE: break;
        case VR_SUBTITLE_DEFER_ASR_ADMISSION: message="ASR GPU admission waiting"; break;
        case VR_SUBTITLE_DEFER_GPU: message="GPU not ready"; break;
        case VR_SUBTITLE_DEFER_CONNECTION: message="upstream connection unavailable"; break;
        case VR_SUBTITLE_DEFER_PROVIDER: message="subtitle provider temporarily unavailable"; break;
        case VR_SUBTITLE_DEFER_DISK: message="disk space unavailable"; break;
        default: vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle deferral reason");return false;
    }
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    bool okay=false,triggered=false;
    char gen[16],task_id[37];
    if (!database||!lease||!error||lease->generation<1||
        !memchr(lease->job_id,'\0',sizeof(lease->job_id))||
        !memchr(lease->workflow_id,'\0',sizeof(lease->workflow_id))||
        !memchr(lease->task_id,'\0',sizeof(lease->task_id))||
        !memchr(lease->lease_token,'\0',sizeof(lease->lease_token))||
        !memchr(lease->operation_key,'\0',sizeof(lease->operation_key))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid native subtitle deferral");return false;
    }
    char detail[sizeof(error->message)],delay[16];
    unsigned seconds=60;
    if(reason==VR_SUBTITLE_DEFER_PROVIDER&&error->code==VR_ERROR_RATE_LIMITED&&error->retry_after_seconds){
        seconds=error->retry_after_seconds>86400?86400:error->retry_after_seconds;
        snprintf(detail,sizeof(detail),"%s",error->message);message=detail;
    }
    snprintf(delay,sizeof(delay),"%u",seconds);
    snprintf(gen,sizeof(gen),"%d",lease->generation);
    const char *p[]={lease->task_id,lease->workflow_id,lease->job_id,lease->lease_token,gen,
                      lease->operation_key};
    if (!vr_db_transaction_begin(database,&tx,error))goto done;
    /* Cooperative pause does not acquire this gate in Rust; only a typed
     * infrastructure deferral needs to serialize the circuit sample. */
    if (message) {
        if (!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
                                     0,NULL,&row,error))goto done;
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_query(tx,"SELECT id::text FROM tasks WHERE id=$1::uuid"
        " AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE",1,p,&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    const char *canonical=vr_db_result_value(row,0,0,NULL);
    if (!canonical||strlen(canonical)!=36U)goto stale;
    memcpy(task_id,canonical,37U);vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_workflows WHERE id=$2::uuid"
        " AND task_id=$1::uuid AND state='running' AND generation=$3::integer AND current_stage='subtitle' FOR UPDATE",
        3,(const char *const[]){task_id,lease->workflow_id,gen},&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_jobs WHERE"
        " task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::integer AND stage='subtitle' AND operation_key=$6 AND state='running'"
        " AND lease_until>clock_timestamp() FOR UPDATE",6,p,&row,error))goto done;
    if (vr_db_result_rows(row)!=1U)goto stale;
    vr_db_result_free(row);row=NULL;
    /* Same durable identity and wall clock rechecked after lock acquisition.
     * UPDATE predicate is not evaluated before waiting on an unrelated Job lock. */
    if (!vr_db_transaction_query(tx,
        "UPDATE operation_inbox SET status='pending',lease_token=NULL,lease_owner=NULL,lease_until=NULL,"
        " attempt_count=GREATEST(0,attempt_count-1),available_at=clock_timestamp()+CASE WHEN $7::text IS NULL"
        " THEN interval '0 seconds' ELSE $8::int*interval '1 second' END,last_error=COALESCE($7,last_error),updated_at=now()"
        " WHERE task_id=$1::uuid AND workflow_id=$2::uuid AND id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::integer AND stage='subtitle' AND operation_key=$6 AND status='running'"
        " AND runtime_engine='rust-v2' AND lease_until>clock_timestamp()",
        8,(const char *const[]){p[0],p[1],p[2],p[3],p[4],p[5],message,delay},&row,error))goto done;
    unsigned long count=0;
    if (!vr_db_result_affected_rows(row,&count)||count!=1UL)goto stale;
    vr_db_result_free(row);row=NULL;
    if (!download_settlement_command(tx,"UPDATE subtitle_jobs SET status='queued',lease_owner=NULL,"
        " lease_until=NULL,heartbeat_at=NULL,updated_at=now() WHERE id=$1::uuid AND operation_key=$2"
        " AND task_id=$3::uuid AND status::text='running'",3,
        (const char *const[]){lease->job_id,lease->operation_key,task_id},false,error))goto done;
    if (!download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),"
        " $1::uuid,$2::uuid,$3::text,jsonb_build_object('stage','subtitle','reason',$4::text))",4,
        (const char *const[]){lease->workflow_id,lease->job_id,message?"job.infrastructure_deferred":"job.global_paused",message},true,error))goto done;
    if(reason==VR_SUBTITLE_DEFER_DISK&&
       !failure_record_queue_error(tx,task_id,"subtitle",message,strlen(message),&triggered)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to record subtitle infrastructure deferral");goto done;
    }
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
stale:
    vr_error_set(error,VR_ERROR_CONFLICT,"pause lease no longer owned");
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);return okay;
}

bool vr_download_worker_fail(vr_db_pool *database, const vr_download_job_lease *lease,
                             const char *message, vr_error *error) {
    return download_worker_settle(database,lease,true,false,message,error);
}

bool vr_download_worker_defer(vr_db_pool *database, const vr_download_job_lease *lease,
                              const char *infrastructure, vr_error *error) {
    return download_worker_settle(database,lease,false,false,infrastructure,error);
}

/* Adapter for the already qualified syscall errno path. Do not map
 * VR_ERROR_UNAVAILABLE, text, HTTP status or downloader diagnostics to
 * Rust Upstream predicates. Preserve the existing fenced SQL function. */
bool vr_download_worker_defer_io(vr_db_pool *database, const vr_download_job_lease *lease,
                                 const vr_error *io_failure, vr_error *error) {
    if (!database || !lease || !error || !io_failure || !io_failure->system_errno) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid typed download I/O deferral");
        return false;
    }
    const vr_worker_fault fault={
        .kind=VR_WORKER_FAULT_IO,
        .io_errno=io_failure->system_errno
    };
    const char *reason=vr_worker_infrastructure_reason(VR_WORKER_STAGE_DOWNLOAD,&fault);
    if (!reason) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"download I/O failure is not deferrable");
        return false;
    }
    return vr_download_worker_defer(database,lease,reason,error);
}

bool vr_download_worker_scope_defer(vr_db_pool *database, const vr_download_job_lease *lease,
                                    const char *reason, vr_error *error) {
    return download_worker_settle(database,lease,false,true,reason,error);
}

/* Match the resident YouDub lane both before LIMIT and under the task and
 * workflow locks. Missing inputs or a busy render slot cannot rescue an
 * exhausted attempt, so this deliberately has no file or capacity checks. */
#define YOUDUB_EXHAUSTED_SCOPE \
    "(j.stage='dubbing' AND w.task_id=j.task_id AND w.current_stage IN ('render','publish','dubbing')" \
    " AND w.configuration->'parallel_youdub'='true'::jsonb" \
    " AND NOT w.configuration ? 'post_publish_p2' AND NOT COALESCE(w.configuration->'parallel_echo'='true',false)" \
    " AND COALESCE(w.configuration#>>'{dubbing,provider}',w.configuration#>>'{dubbing,tts_provider}','voxcpm2')='voxcpm2'" \
    " AND t.stopped_status IS NULL AND t.status NOT IN ('failed','published','publishing') AND j.external_ticket IS NULL" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_dubbing_runs WHERE job_id=j.id)" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation))"

/* A crash may precede mirror creation. If a mirror exists, require
 * positive ownership evidence before retiring it with the operation. */
#define SUBTITLE_EXHAUSTED_PARENT \
    " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id" \
    " JOIN tasks t ON t.id=j.task_id WHERE j.stage='subtitle' AND w.current_stage=j.stage" \
    " AND w.state='running' AND w.generation=j.generation AND t.runtime_owner='rust'" \
    " AND t.stopped_status IS NULL AND t.status NOT IN ('failed','canceled','published','publishing')" \
    " AND j.external_ticket IS NULL AND j.attempts>=j.max_attempts" \
    " AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))" \
    " AND NOT EXISTS(SELECT FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)"
#define SUBTITLE_MIRROR_SCOPE(lock) \
    "(NOT EXISTS(SELECT FROM subtitle_jobs s WHERE s.id=j.id) OR EXISTS(" \
    " SELECT FROM subtitle_jobs s WHERE s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key" \
    " AND ((s.status='queued' AND s.lease_owner IS NULL AND s.lease_until IS NULL)" \
    " OR (s.status='running' AND s.lease_owner=j.lease_token::text AND s.lease_until<=clock_timestamp()))" lock "))"
#define SUBTITLE_EXHAUSTED_SCOPE(lock) SUBTITLE_EXHAUSTED_PARENT " AND " SUBTITLE_MIRROR_SCOPE(lock)

static bool worker_exhausted_limits(vr_db_transaction *tx, vr_error *error) {
    vr_db_result *settings=NULL;
    const bool okay=vr_db_transaction_query(tx,
        "SELECT set_config('lock_timeout','1s',true),set_config('statement_timeout','3s',true)",
        0,NULL,&settings,error);
    vr_db_result_free(settings);
    return okay;
}

/* The global Rust loop reconciles crashed final attempts independently of
 * queue pause. This one bounded maintenance primitive does not claim or
 * execute jobs, quarantine publication, or start a worker. Each candidate
 * uses Task -> Workflow -> Job locks, with a fresh eligibility recheck. */
static bool worker_reconcile_exhausted_one(vr_db_pool *database,const char *id,
    const char *task,const char *flow,const char *scope,bool *changed,vr_error *error) {
    static const char message[]="stage attempt budget exhausted after worker lease expiry";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL,*updated=NULL;
    bool okay=false;
    *changed=false;
    if (!vr_db_transaction_begin(database,&tx,error) || !worker_exhausted_limits(tx,error)) goto done;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
        " AND status<>'canceled'::task_status FOR UPDATE",1,(const char *const[]){task},&row,error)) goto done;
    if (vr_db_result_rows(row)==0U) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND state='running' FOR UPDATE",2,(const char *const[]){flow,task},&row,error)) goto done;
    if (vr_db_result_rows(row)==0U) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    const bool subtitle_scope=!strcmp(scope,"subtitle");
    bool has_mirror=false;
    if (subtitle_scope) {
        const char *identity[]={id,task,flow};
        if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid AND task_id=$2::uuid"
            " AND workflow_id=$3::uuid AND stage='subtitle' FOR UPDATE SKIP LOCKED",3,identity,&row,error)) goto done;
        if (!vr_db_result_rows(row)) {
            fprintf(stderr,"subtitle exhaustion held: operation lock unavailable (%s)\n",id);
            okay=true;goto done;
        }
        vr_db_result_free(row);row=NULL;
        /* Re-read in a new snapshot after locking the job, then lock its
         * mirror before clearing the operation's original lease token. */
        if (!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT FROM subtitle_jobs s WHERE s.id=j.id)"
            SUBTITLE_EXHAUSTED_SCOPE(" FOR UPDATE OF s SKIP LOCKED")
            " AND j.id=$1::uuid AND j.task_id=$2::uuid AND j.workflow_id=$3::uuid",3,identity,&row,error)) goto done;
        if (!vr_db_result_rows(row)) {
            fprintf(stderr,"subtitle exhaustion held: eligibility or mirror lease changed (%s)\n",id);
            okay=true;goto done;
        }
        has_mirror=!strcmp(vr_db_result_value(row,0,0,NULL),"t");
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_query(tx,
        "UPDATE vr2_jobs j SET state='failed',last_error=$4,lease_token=NULL,lease_until=NULL,"
        " finished_at=now(),updated_at=now()"
        " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.workflow_id=$3::uuid"
        " AND j.stage<>'publish' AND j.attempts>=j.max_attempts"
        " AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))"
        " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.state='running'"
        " AND (($5='all' AND j.stage<>'subtitle') OR ($5='subtitle' AND j.stage='subtitle')"
        " OR ($5='download' AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=j.task_id AND " VR_DOWNLOAD_RESIDENT_SCOPE "))"
        " OR ($5='youdub' AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=j.task_id AND " YOUDUB_EXHAUSTED_SCOPE "))"
        " OR ($5='render' AND j.stage='render' AND w.task_id=j.task_id"
        " AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=j.task_id AND t.stopped_status IS NULL)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer"
        " WHERE newer.task_id=j.task_id AND newer.generation>w.generation)))"
        " AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb"
        " OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=j.generation)"
        " RETURNING j.stage,j.attempts::text",
        5,(const char *const[]){id,task,flow,message,scope},&updated,error)) goto done;
    if (vr_db_result_rows(updated)==0U) {okay=true;goto done;}
    const char *stage=vr_db_result_value(updated,0,0,NULL),*attempts=vr_db_result_value(updated,0,1,NULL);
    if (vr_db_result_rows(updated)!=1U || !stage || !attempts) {
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid exhausted job update");goto done;
    }
    if (strcmp(stage,"subtitle")==0 && (!subtitle_scope || has_mirror) &&
        !download_settlement_command(tx,
        "UPDATE subtitle_jobs s SET status='failed',error_message=$2,lease_owner=NULL,lease_until=NULL,"
        " updated_at=now() FROM vr2_jobs j WHERE j.id=$1::uuid AND s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key",
        2,(const char *const[]){id,message},has_mirror,error)) goto done;
    if (!vr_db_transaction_query(tx,
        "SELECT $2::text='dubbing' AND COALESCE((configuration->'parallel_echo'='true'::jsonb"
        " OR configuration->'parallel_youdub'='true'::jsonb),false) AND current_stage<>'dubbing'"
        " FROM vr2_workflows WHERE id=$1::uuid",
        2,(const char *const[]){flow,stage},&row,error)) goto done;
    const char *independent=vr_db_result_value(row,0,0,NULL);
    if (!independent || (strcmp(independent,"t")!=0&&strcmp(independent,"f")!=0)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid exhausted job workflow cursor");goto done;
    }
    if (strcmp(independent,"f")==0 &&
        (!download_settlement_command(tx,
         "UPDATE vr2_workflows SET state='failed',last_error=$2,updated_at=now() WHERE id=$1::uuid",
         2,(const char *const[]){flow,message},true,error) ||
         !download_settlement_command(tx,
         "UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',error_message=$2,"
         " updated_at=now() WHERE id=$1::uuid AND status NOT IN ('published'::task_status,'canceled'::task_status)",
         2,(const char *const[]){task,message},false,error))) goto done;
    if (!download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.failed_attempt',"
        " jsonb_build_object('stage',$3::text,'attempts',$4::integer,'state','failed',"
        " 'reason','lease_attempt_budget_exhausted'))",
        4,(const char *const[]){flow,id,stage,attempts},true,error)) goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    *changed=okay;
done:
    vr_db_result_free(row);
    vr_db_result_free(updated);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

/* Explicit operator checkpoint admission for the selected subtitle or
 * post-publication dubbing branch of Scheduler::recover_failed_media.
 * Does not start a worker, execute dubbing, modify publication evidence,
 * submit anything or create/replace media. */
static bool recover_failed_media(vr_db_pool *database,const char *storage_root,
    const char *job_id,bool dubbing,vr_error *error) {
    static const char exhausted[]="stage attempt budget exhausted after worker lease expiry";
    static const char translation[]="stage is not available: translation is not a JSON object";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false,is_null=false;
    char task[37],flow[37],attempts[16],key[1025];
    const char *reason=NULL;
    char *owned_reason=NULL;
    const char *wanted=dubbing?"dubbing":"subtitle";
    int fd[2]={-1,-1};
    if (!database || !storage_root || !job_id || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,dubbing?"invalid failed dubbing recovery arguments":"invalid failed subtitle recovery arguments");
        return false;
    }
    if (!vr_db_transaction_begin(database,&tx,error)) goto done;
    if (!vr_db_transaction_query(tx,"SELECT task_id::text,workflow_id::text FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){job_id},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto missing;
    if (!failure_cell_copy(row,0,0,task,sizeof(task),false,&is_null) ||
        !failure_cell_copy(row,0,1,flow,sizeof(flow),false,&is_null)) goto invalid;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){task},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto missing;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM pipeline_runs WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){flow},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto missing;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT j.stage,j.attempts::text,CASE WHEN $2='dubbing' AND octet_length(j.last_error)>65536 THEN left(j.last_error,40) ELSE j.last_error END,"
        /* Rust decodes the entire configuration into serde_json::Value
         * before selecting even the subtitle branch. Bound projection
         * inside PG without retrieving arbitrary opaque configuration. */
        " CASE WHEN octet_length(w.configuration::text)>2097152 THEN 'bounded'"
        " WHEN jsonb_path_exists(w.configuration,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(w.configuration,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid'"
        " WHEN jsonb_path_exists(w.configuration,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded'"
        " ELSE 'ok' END,t.status::text AS task_status,"
        " (octet_length(j.last_error)>65536)::text"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.id=$1::uuid AND j.state='failed' AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND j.attempts>=j.max_attempts AND w.state='failed' AND w.generation=j.generation AND w.current_stage=j.stage"
        " AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.source_license::text<>'unknown'"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs other WHERE other.task_id=t.id AND other.state IN ('pending','running','awaiting','unknown'))"
        " AND NOT EXISTS(SELECT 1 FROM publish_batches b WHERE b.task_id=t.id AND b.state::text<>'succeeded')"
        " FOR UPDATE OF j",2,(const char *const[]){job_id,wanted},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) {
        vr_error_set(error,VR_ERROR_CONFLICT,"failed operation is not safely recoverable");goto done;
    }
    const char *stage=vr_db_result_value(row,0,0,NULL);
    const char *detail=vr_db_result_value(row,0,2,NULL);
    const char *configuration=vr_db_result_value(row,0,3,NULL);
    const char *status=vr_db_result_value(row,0,4,NULL);
    const char *oversized=vr_db_result_value(row,0,5,NULL);
    if (!stage || !detail || !status || !configuration || !oversized ||
        !failure_cell_copy(row,0,1,attempts,sizeof(attempts),false,&is_null)) goto invalid;
    if (!strcmp(configuration,"invalid")) {
        vr_error_set(error,VR_ERROR_INTERNAL,dubbing?"failed dubbing workflow configuration cannot decode as serde JSON Value":"failed subtitle workflow configuration cannot decode as serde JSON Value");goto done;
    }
    if (!strcmp(configuration,"bounded")) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,dubbing?"failed dubbing workflow configuration exceeds safe decode proof":"failed subtitle workflow configuration exceeds safe decode proof");goto done;
    }
    if (strcmp(configuration,"ok")) goto invalid;
    if (strcmp(stage,wanted)) goto ineligible;
    if (dubbing) {
        if (strcmp(status,"published") ||
            (strncmp(detail,"conflict: nvidia-smi GPU memory query",sizeof("conflict: nvidia-smi GPU memory query")-1U) &&
             strncmp(detail,"conflict: GPU free VRAM is only ",sizeof("conflict: GPU free VRAM is only ")-1U))) goto ineligible;
        if (strcmp(oversized,"false")) {
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"failed dubbing error exceeds safe receipt bound");goto done;
        }
        owned_reason=strdup(detail);
        if (!owned_reason) goto invalid;
        reason=owned_reason;
    } else {
        if (!strcmp(detail,exhausted)) reason=exhausted;
        else if (!strcmp(detail,translation)) reason=translation;
        if (strcmp(status,"failed") || !reason) goto ineligible;
    }
    vr_db_result_free(row);row=NULL;
    if (dubbing) {
        /* The original selected configuration is locked by pipeline_runs.
         * Compare exact text, never coerce non-string post_publish_p2 to UUID. */
        if (!vr_db_transaction_query(tx,
            "SELECT COALESCE(w.configuration->'post_publish_auto_append'='true'::jsonb"
            " AND jsonb_typeof(w.configuration->'post_publish_p2')='string'"
            " AND EXISTS(SELECT 1 FROM vr2_jobs p WHERE p.workflow_id=w.id AND p.stage='publish'"
            " AND p.state='succeeded' AND p.id::text=w.configuration->>'post_publish_p2')"
            " AND (SELECT count(*) FROM publish_jobs WHERE task_id=$1::uuid AND state::text='published' AND bvid IS NOT NULL AND NOT upload_active)=1"
            " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid AND (state::text<>'published' OR upload_active))"
            " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid),false)::text"
            " FROM vr2_workflows w WHERE w.id=$2::uuid",
            2,(const char *const[]){task,flow},&row,error)) goto done;
        const char *eligible=vr_db_result_value(row,0,0,NULL);
        if (!eligible || vr_db_result_rows(row)!=1U) goto invalid;
        if (strcmp(eligible,"true")) goto ineligible;
    } else {
        if (!vr_db_transaction_query(tx,
            "SELECT (EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid) OR"
            " EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid))::text",
            1,(const char *const[]){task},&row,error)) goto done;
        const char *published=vr_db_result_value(row,0,0,NULL);
        if (!published || vr_db_result_rows(row)!=1U) goto invalid;
        if (strcmp(published,"false")!=0) goto ineligible;
    }
    vr_db_result_free(row);row=NULL;
    /* Preserve the latest raw row choice (not the newest existing file).
     * Only regular, nonempty media is required, not SHA or size agreement. */
    if (!vr_db_transaction_query(tx,
        "SELECT DISTINCT ON (kind) storage_key FROM assets WHERE task_id=$1::uuid"
        " AND (kind::text='video_raw' OR ($2='dubbing' AND kind::text='subtitle_srt'))"
        " ORDER BY kind,created_at DESC,id DESC",2,(const char *const[]){task,wanted},&row,error)) goto done;
    size_t required=dubbing?2U:1U;
    if (vr_db_result_rows(row)!=required) {
        vr_error_set(error,VR_ERROR_CONFLICT,"required source assets missing");goto done;
    }
    for (size_t i=0;i<required;i++) {
        if (!failure_cell_copy(row,i,0,key,sizeof(key),false,&is_null)) {
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage key");goto done;
        }
        uint64_t size=0;
        fd[i]=vr_storage_open_file(storage_root,key,&size,error);
        if (fd[i]<0 && error->code==VR_ERROR_INVALID_ARGUMENT) goto done;
        if (fd[i]<0 || size==0U) {
            vr_error_set(error,VR_ERROR_CONFLICT,"required source file absent");goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    /* The safe descriptor remains open through commit; no content read or
     * mutation and no claim of a filesystem/DB atomic admission fence. */
    if (!download_settlement_command(tx,
        "UPDATE vr2_jobs SET state='pending',attempts=0,last_error=NULL,finished_at=NULL,available_at=now(),updated_at=now() WHERE id=$1::uuid AND state='failed'",
        1,(const char *const[]){job_id},true,error) ||
        !download_settlement_command(tx,
        "UPDATE vr2_workflows SET state='running',last_error=NULL,updated_at=now() WHERE id=$1::uuid AND state='failed'",
        1,(const char *const[]){flow},true,error)) goto done;
    if (!dubbing && (!download_settlement_command(tx,
        "UPDATE subtitle_jobs SET status='queued',error_message=NULL,lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now() WHERE id=$1::uuid AND status::text='failed'",
        1,(const char *const[]){job_id},false,error) ||
        !download_settlement_command(tx,
        "UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid AND status='failed'::task_status",
        1,(const char *const[]){task},true,error))) goto done;
    if (!download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.operator_recovered',"
        " jsonb_build_object('stage',$5::text,'previous_attempts',$3::integer,'previous_error',$4::text))",
        5,(const char *const[]){flow,job_id,attempts,reason,wanted},true,error)) goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
ineligible:
    vr_error_set(error,VR_ERROR_CONFLICT,"failure or publication evidence does not permit checkpoint recovery");goto done;
missing:
    vr_error_set(error,VR_ERROR_NOT_FOUND,"failed operation or parent not found");goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,dubbing?"invalid failed dubbing recovery row":"invalid failed subtitle recovery row");
done:
    for (size_t i=0;i<2U;i++) if (fd[i]>=0) (void)close(fd[i]);
    free(owned_reason);
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

bool vr_worker_recover_failed_subtitle(vr_db_pool *database,const char *storage_root,const char *job_id,vr_error *error) {
    return recover_failed_media(database,storage_root,job_id,false,error);
}
bool vr_worker_recover_failed_dubbing(vr_db_pool *database,const char *storage_root,const char *job_id,vr_error *error) {
    return recover_failed_media(database,storage_root,job_id,true,error);
}

/* Preserve the Rust gateway trim only for this new startup gate; invalid
 * or oversized process environment bytes conservatively forbid recovery. */
bool vr_worker_reboot_topology_local(bool remote_renderer_enabled,const char *worker_gateway) {
    if (remote_renderer_enabled) return false;
    if (!worker_gateway) return true;
    const size_t n=strlen(worker_gateway);
    if (n>(size_t)INT32_MAX) return false;
    int32_t i=0;
    while (i<(int32_t)n) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)worker_gateway,i,(int32_t)n,cp);
        if (cp<0 || !u_isUWhiteSpace(cp)) return false;
    }
    return true;
}

/* Rust startup uses these files, not gethostname. Read the complete UTF-8
 * value and trim Unicode whitespace as str::trim does. Oversize, embedded
 * NUL, invalid UTF-8 or I/O failure mean no trustworthy identity. */
static bool reboot_identity(const char *path,char *buf,size_t capacity) {
    FILE *f=fopen(path,"rb");
    if (!f) return false;
    const size_t n=fread(buf,1U,capacity,f);
    const bool complete=n<capacity && feof(f) && !ferror(f);
    fclose(f);
    if (!complete || memchr(buf,'\0',n)) return false;
    int32_t first=(int32_t)n,last=0,i=0;
    while (i<(int32_t)n) {
        const int32_t start=i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)buf,i,(int32_t)n,cp);
        if (cp<0) return false;
        if (!u_isUWhiteSpace(cp)) {
            if (first==(int32_t)n) first=start;
            last=i;
        }
    }
    /* Empty identity has no proof of the same host or a different boot. */
    if (last<=first) return false;
    memmove(buf,buf+first,(size_t)(last-first));
    buf[last-first]='\0';
    return true;
}

static bool worker_reboot_one(vr_db_pool *database,const char *id,const char *task,
    const char *flow,const char *token,bool *changed,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false;
    *changed=false;
    if (!vr_db_transaction_begin(database,&tx,error)) goto done;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){task},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto missing;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM pipeline_runs WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){flow},&row,error)) goto done;
    if (vr_db_result_rows(row)!=1U) goto missing;
    vr_db_result_free(row);row=NULL;
    /* Lock in producer order (task, workflow, operation, mirror). A claim
     * may have crashed before mirror creation. If there is a running mirror,
     * its owner is the old token, not the operation's lease_owner label. */
    const char *identity[]={id,token,task,flow};
    if (!vr_db_transaction_query(tx,
        "SELECT j.stage FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id"
        " JOIN tasks t ON t.id=j.task_id WHERE j.id=$1::uuid AND j.lease_token=$2::uuid"
        " AND j.task_id=$3::uuid AND j.workflow_id=$4::uuid AND j.state='running'"
        " AND j.stage IN ('download','subtitle','render','dubbing')"
        " AND w.state='running' AND w.generation=j.generation AND t.runtime_owner='rust'"
        " AND t.status<>'canceled' AND t.stopped_status IS NULL FOR UPDATE OF j",
        4,identity,&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    char stage[32];
    bool is_null=false;
    if (!failure_cell_copy(row,0,0,stage,sizeof(stage),false,&is_null)) goto invalid;
    vr_db_result_free(row);row=NULL;
    if (!strcmp(stage,"subtitle")) {
        if (!vr_db_transaction_query(tx,
            "SELECT CASE WHEN s.task_id=j.task_id AND s.operation_key=j.operation_key THEN CASE"
            " WHEN s.status='running' AND s.lease_owner=j.lease_token::text THEN 'reset'"
            " WHEN s.status='queued' AND s.lease_owner IS NULL AND s.lease_until IS NULL THEN 'idle' END END"
            " FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE j.id=$1::uuid FOR UPDATE OF s",
            1,identity,&row,error)) goto done;
        if (vr_db_result_rows(row) && vr_db_result_is_null(row,0,0)) {
            /* Do not refund or clear either lease; repeated startup must not
             * create duplicate audit entries for the same held claim. */
            vr_db_result_free(row);row=NULL;
            if (!download_settlement_command(tx,
                "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                " SELECT gen_random_uuid(),$3::uuid,$1::uuid,'job.reboot_held',"
                " jsonb_build_object('stage','subtitle','reason','subtitle mirror ownership conflict','lease_token',$2::text)"
                " WHERE NOT EXISTS(SELECT FROM workflow_events WHERE job_id=$1::uuid AND workflow_id=$3::uuid"
                " AND kind='job.reboot_held' AND details->>'lease_token'=$2)",
                3,(const char *const[]){id,token,flow},false,error)) goto done;
            okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
        }
        const bool reset=vr_db_result_rows(row) && !strcmp(vr_db_result_value(row,0,0,NULL),"reset");
        vr_db_result_free(row);row=NULL;
        if (reset && !download_settlement_command(tx,
            "UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,"
            " updated_at=now() FROM vr2_jobs j WHERE j.id=$1::uuid AND j.lease_token=$2::uuid AND s.id=j.id"
            " AND s.task_id=j.task_id AND s.operation_key=j.operation_key AND s.lease_owner=j.lease_token::text"
            " AND s.status='running'",2,identity,true,error)) goto done;
    }
    if (!download_settlement_command(tx,
        "UPDATE operation_inbox SET status='pending',attempt_count=GREATEST(0,attempt_count-1),lease_token=NULL,"
        " lease_owner=NULL,lease_until=NULL,available_at=now(),updated_at=now() WHERE id=$1::uuid AND lease_token=$2::uuid"
        " AND task_id=$3::uuid AND workflow_id=$4::uuid AND status='running' AND runtime_engine='rust-v2'",
        4,identity,true,error) || !download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.reboot_recovered',"
        " jsonb_build_object('stage',$3::text,'reason','previous host boot ended'))",
        3,(const char *const[]){flow,id,stage},true,error)) goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    *changed=okay;
    goto done;
missing:
    vr_error_set(error,VR_ERROR_NOT_FOUND,"previous-boot recovery parent disappeared");
    goto done;
invalid:
    vr_error_set(error,VR_ERROR_INTERNAL,"invalid previous-boot recovery result");
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

bool vr_worker_recover_after_reboot(vr_db_pool *database,unsigned long *changed,vr_error *error) {
    static const char query[] =
        "SELECT j.id::text,j.task_id::text,j.workflow_id::text,j.lease_token::text FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.state='running' AND j.lease_token IS NOT NULL AND j.stage IN ('download','subtitle','render','dubbing')"
        " AND w.state='running' AND w.generation=j.generation"
        " AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id AND e.kind='job.claimed'"
        " AND e.details->>'lease_token'=j.lease_token::text AND e.details->>'host'=$1 AND e.details->>'boot_id'<>$2)"
        /* Deliberate allocation bound: refuse entire oversized snapshot
         * rather than silently recover a prefix of the one-shot operation. */
        " LIMIT 100001";
    char host[4096],boot[4096];
    vr_db_result *rows=NULL;
    char (*ids)[4][37]=NULL;
    bool okay=false;
    if (!database || !changed || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid previous-boot recovery arguments");
        return false;
    }
    *changed=0UL;
    vr_error_clear(error);
    if (!reboot_identity("/proc/sys/kernel/random/boot_id",boot,sizeof(boot)) ||
        !reboot_identity("/etc/hostname",host,sizeof(host))) return true;
    if (!vr_db_query_params(database,query,2,(const char *const[]){host,boot},&rows,error)) goto done;
    const size_t count=vr_db_result_rows(rows);
    if (vr_db_result_columns(rows)!=4U || count>100000U) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"previous-boot recovery candidate snapshot exceeds safety bound");
        goto done;
    }
    if (count>0U) {
        ids=calloc(count,sizeof(*ids));
        if (!ids) {
            vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"previous-boot recovery candidate allocation failed");
            goto done;
        }
    }
    for (size_t i=0;i<count;++i) for (size_t j=0;j<4U;++j) {
        bool is_null=false;
        if (!failure_cell_copy(rows,i,j,ids[i][j],sizeof(ids[i][j]),false,&is_null) ||
            strlen(ids[i][j])!=36U) {
            vr_error_set(error,VR_ERROR_INTERNAL,"invalid previous-boot recovery identity");
            goto done;
        }
    }
    vr_db_result_free(rows);rows=NULL;
    for (size_t i=0;i<count;++i) {
        bool updated=false;
        if (!worker_reboot_one(database,ids[i][0],ids[i][1],ids[i][2],ids[i][3],&updated,error)) goto done;
        if (updated) ++*changed;
    }
    vr_error_clear(error);okay=true;
done:
    vr_db_result_free(rows);
    free(ids);
    return okay;
}

/* Global maintenance, distinct from the per-attempt trace interruption:
 * original Rust checks checkpoint native_job_id/native_lease and the live
 * subtitle job + running workflow only. Do not add owner/task/generation
 * predicates or change checkpoint, lease metadata, or history. */
bool vr_worker_reap_translation_traces(vr_db_pool *database,unsigned long *changed,vr_error *error) {
    static const char query[] =
        "WITH stale AS ("
        " SELECT r.id FROM translation_agent_runs r WHERE r.status='running' AND r.agent_type='subtitle_translation_thinking'"
        " AND r.checkpoint ? 'native_job_id' AND r.updated_at<now()-interval '15 seconds'"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id"
        " WHERE j.id::text=r.checkpoint->>'native_job_id' AND j.runtime_engine='rust-v2' AND j.stage='subtitle'"
        " AND j.lease_token::text=r.checkpoint->>'native_lease' AND j.status='running' AND j.lease_until>now() AND w.state='running')"
        " ORDER BY r.updated_at LIMIT 100 FOR UPDATE OF r SKIP LOCKED)"
        " UPDATE translation_agent_runs r SET status='interrupted',error='worker interrupted',finished_at=now(),updated_at=now() FROM stale WHERE r.id=stale.id";
    vr_db_result *rows=NULL;
    if (!database || !changed || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid translation trace maintenance arguments");
        return false;
    }
    *changed=0UL;
    if (!vr_db_query_params(database,query,0,NULL,&rows,error)) return false;
    bool okay=vr_db_result_affected_rows(rows,changed);
    vr_db_result_free(rows);
    if (!okay) vr_error_set(error,VR_ERROR_INTERNAL,"invalid translation trace maintenance result");
    return okay;
}

/* Never use the statement snapshot that selected an operation to decide
 * whether its mirror can be cleared. Heartbeats can finish while we wait
 * for the operation lock. Read the mirror in a NEW statement, with the old
 * token still present, and retain both rows on any identity/lease conflict. */
#define MEDIA_RECLAIM_SCOPE \
    " FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id AND w.task_id=j.task_id" \
    " JOIN tasks t ON t.id=j.task_id WHERE j.runtime_engine='rust-v2' AND j.status='running'" \
    " AND j.lease_until<=clock_timestamp() AND w.generation=j.generation AND t.runtime_owner='rust'" \
    " AND t.status<>'canceled' AND t.stopped_status IS NULL" \
    " AND (($1='paused' AND w.state='paused' AND j.stage IN ('download','subtitle','render','dubbing')" \
    " AND (w.current_stage=j.stage OR (j.stage='dubbing' AND" \
    " (w.request_json->'parallel_youdub'='true'::jsonb OR w.request_json->'parallel_echo'='true'::jsonb)))" \
    " AND NOT EXISTS(SELECT FROM render_executions e WHERE e.job_id=j.id" \
    " AND e.state IN ('running','uploading') AND e.lease_until>clock_timestamp()))" \
    " OR ($1='subtitle' AND j.stage='subtitle' AND j.attempt_count<j.max_attempts" \
    " AND w.state='running' AND w.current_stage=j.stage))"

static bool worker_reclaim_media_one(vr_db_pool *database,const char *mode,const char *id,
    const char *task,const char *flow,bool *changed,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false;
    *changed=false;
    const char *args[]={mode,id,task,flow};
    if (!vr_db_transaction_begin(database,&tx,error) || !worker_exhausted_limits(tx,error)) goto done;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT id FROM pipeline_runs WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE",
        2,(const char *const[]){flow,task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT j.stage" MEDIA_RECLAIM_SCOPE
        " AND j.id=$2::uuid AND j.task_id=$3::uuid AND j.workflow_id=$4::uuid FOR UPDATE OF j SKIP LOCKED",
        4,args,&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    const bool subtitle=!strcmp(vr_db_result_value(row,0,0,NULL),"subtitle");
    vr_db_result_free(row);row=NULL;
    if (subtitle) {
        if (!vr_db_transaction_query(tx,
            "SELECT COALESCE(s.task_id=j.task_id AND s.operation_key=j.operation_key AND"
            " ((s.status='queued' AND s.lease_owner IS NULL AND s.lease_until IS NULL) OR"
            " (s.status='running' AND s.lease_owner=j.lease_token::text AND s.lease_until<=clock_timestamp())),false)"
            " FROM subtitle_jobs s JOIN operation_inbox j ON j.id=s.id WHERE j.id=$1::uuid FOR UPDATE OF s",
            1,(const char *const[]){id},&row,error)) goto done;
        if (vr_db_result_rows(row) && strcmp(vr_db_result_value(row,0,0,NULL),"t")) {
            fprintf(stderr,"subtitle maintenance held: mirror ownership or active lease conflict (%s, %s)\n",mode,id);
            vr_db_result_free(row);row=NULL;
            if (!download_settlement_command(tx,
                "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                " SELECT gen_random_uuid(),j.workflow_id,j.id,'job.maintenance_held',"
                " jsonb_build_object('stage','subtitle','reason','subtitle mirror ownership or active lease conflict',"
                " 'action',$1::text,'lease_token',j.lease_token::text) FROM operation_inbox j WHERE j.id=$2::uuid"
                " AND NOT EXISTS(SELECT FROM workflow_events e WHERE e.job_id=j.id"
                " AND (e.kind='job.reboot_held' OR (e.kind='job.maintenance_held' AND e.details->>'action'=$1))"
                " AND e.details->>'lease_token' IS NOT DISTINCT FROM j.lease_token::text)",
                2,args,false,error)) goto done;
            okay=vr_db_transaction_commit(tx,error);tx=NULL;goto done;
        }
        vr_db_result_free(row);row=NULL;
        if (!download_settlement_command(tx,
            "UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()"
            " FROM operation_inbox j WHERE j.id=$1::uuid AND s.id=j.id AND s.task_id=j.task_id"
            " AND s.operation_key=j.operation_key AND s.status='running' AND s.lease_owner=j.lease_token::text"
            " AND s.lease_until<=clock_timestamp()",1,(const char *const[]){id},false,error)) goto done;
    }
    if (!strcmp(mode,"paused") && !download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.paused_lease_reclaimed',"
        " jsonb_build_object('previous_lease_until',lease_until,'attempts_preserved',attempt_count)"
        " FROM operation_inbox WHERE id=$1::uuid",1,(const char *const[]){id},true,error)) goto done;
    if (!download_settlement_command(tx,
        "UPDATE operation_inbox SET status='pending',lease_token=NULL,lease_until=NULL,"
        " lease_owner=CASE WHEN $1='paused' THEN NULL ELSE lease_owner END,"
        " heartbeat_at=CASE WHEN $1='paused' THEN NULL ELSE heartbeat_at END,available_at=now(),updated_at=now()"
        " WHERE id=$2::uuid",2,args,true,error)) goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    *changed=okay;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

static bool worker_reclaim_media(vr_db_pool *database,const char *mode,unsigned long *changed,vr_error *error) {
    vr_db_result *rows=NULL;
    char ids[100][3][37];
    if (!database || !changed || !error) return false;
    *changed=0;
    /* Eligible rows first: held mirrors cannot starve healthy work at LIMIT.
     * Spare capacity also audits conflicts without changing their rows. */
    if (!vr_db_query_params(database,"SELECT j.id::text,j.task_id::text,j.workflow_id::text" MEDIA_RECLAIM_SCOPE
        " ORDER BY NOT " SUBTITLE_MIRROR_SCOPE("") ",j.lease_until,j.id LIMIT 100",
        1,(const char *const[]){mode},&rows,error)) return false;
    const size_t count=vr_db_result_rows(rows);
    for (size_t i=0;i<count;++i) for (size_t k=0;k<3;++k) {
        bool null=false;
        if (!failure_cell_copy(rows,i,k,ids[i][k],sizeof(ids[i][k]),false,&null)) {
            vr_db_result_free(rows);vr_error_set(error,VR_ERROR_INTERNAL,"invalid reclaim candidate");return false;
        }
    }
    vr_db_result_free(rows);
    for (size_t i=0;i<count;++i) {
        bool updated=false;
        if (!worker_reclaim_media_one(database,mode,ids[i][0],ids[i][1],ids[i][2],&updated,error)) return false;
        if (updated) ++*changed;
    }
    return true;
}

bool vr_worker_requeue_expired_subtitles(vr_db_pool *database,unsigned long *changed,vr_error *error) {
    return worker_reclaim_media(database,"subtitle",changed,error);
}

bool vr_worker_reclaim_paused_media(vr_db_pool *database,unsigned long *changed,vr_error *error) {
    return worker_reclaim_media(database,"paused",changed,error);
}

/* The physical owner is not exposed by vr2_jobs. Never adopt another
 * executor's lease or a native-batch waiter (owned by batch recovery). */
#define EXPIRED_C_PUBLISH \
    " FROM operation_inbox j JOIN vr2_workflows w ON w.id=j.workflow_id" \
    " AND w.task_id=j.task_id AND w.generation=j.generation JOIN tasks t ON t.id=j.task_id" \
    " WHERE j.runtime_engine='rust-v2' AND j.stage='publish' AND j.lease_owner='" VR_BILI_NATIVE_OWNER "'" \
    " AND j.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text" \
    " AND j.attempt_count=1 AND j.max_attempts=1 AND t.runtime_owner='rust' AND t.status='publishing'" \
    " AND t.stopped_status IS NULL AND w.state='running' AND w.current_stage='publish'" \
    " AND NOT EXISTS(SELECT FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)" \
    " AND COALESCE(j.external_ticket,'') NOT LIKE 'native-batch:%'" \
    " AND ((j.status='running' AND j.lease_token IS NOT NULL AND isfinite(j.lease_until) AND j.lease_until<=now())" \
    " OR (j.status='awaiting' AND j.lease_token IS NULL AND j.lease_until IS NULL" \
    " AND j.updated_at<now()-interval '48 hours'))"

/* The original receipt and its Python inbox have 48h reservation leases,
 * not the stage's 4h05m execution lease. Check their identities, not expiry.
 * Compare text so a malformed mapping cannot poison the entire scan. */
#define PUBLISH_ORIGINAL \
    " SELECT p.id FROM publish_jobs p JOIN operation_inbox i ON i.operation_key=p.operation_key" \
    " WHERE p.task_id=t.id AND p.id::text=COALESCE(w.configuration#>>'{bilibili_direct_v1,publish_job_id}'," \
    " w.configuration->>'bilibili_auto_job_id') AND p.operation_key='publish-job:'||p.id::text" \
    " AND NOT (w.configuration ?& ARRAY['bilibili_direct_v1','bilibili_auto_job_id'])" \
    " AND p.account_id IS NOT DISTINCT FROM p.bili_account_id" \
    " AND p.account_id::text IS NOT DISTINCT FROM (w.configuration#>>'{bilibili_direct_v1,account_id}')" \
    " AND p.platform='bilibili' AND p.state='submitting' AND p.lease_owner='rust-v2'" \
    " AND p.finished_at IS NULL AND i.runtime_engine='python' AND i.status='processing'" \
    " AND (i.task_id IS NULL OR i.task_id=t.id) AND i.workflow_id IS NULL" \
    " AND i.lease_owner='rust-v2' AND i.lease_token IS NULL AND i.completed_at IS NULL AND " VR_BILI_DIRECT_SCOPE

#define PUBLISH_UNMAPPED \
    " (NOT (w.configuration ?| ARRAY['bilibili_direct_v1','bilibili_auto_job_id'])" \
    " AND t.active_publish_batch_id IS NULL AND NOT EXISTS(SELECT FROM publish_jobs p WHERE p.task_id=t.id))"

static bool worker_quarantine_publish_one(vr_db_pool *database,const char *id,
    const char *task,const char *flow,const char *lease,const char *batch,const char *receipt,
    bool *changed,vr_error *error) {
    static const char details[] =
        "{\"recovery\":\"unknown\",\"error\":\"native publish lease expired; confirm external Bilibili archive manually\","
        "\"native_bilibili\":true,\"confirmed\":false,\"verify_platform_before_retry\":true}";
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false;
    *changed=false;
    /* Match the native publisher's lock order. The scan is only a hint;
     * recheck the current binding, original lease and expiry under lock. */
    if (!vr_db_transaction_begin(database,&tx,error) || !worker_exhausted_limits(tx,error)) goto done;
    if (!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid"
        " AND active_publish_batch_id IS NOT DISTINCT FROM $2::uuid FOR UPDATE SKIP LOCKED",
        2,(const char *const[]){task,batch},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (batch) {
        if (!vr_db_transaction_query(tx,"SELECT id FROM publish_batches WHERE id=$1::uuid"
            " AND task_id=$2::uuid AND state='active' FOR UPDATE SKIP LOCKED",
            2,(const char *const[]){batch,task},&row,error)) goto done;
        if (!vr_db_result_rows(row)) {okay=true;goto done;}
        vr_db_result_free(row);row=NULL;
    }
    if (!vr_db_transaction_query(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid"
        " FOR UPDATE SKIP LOCKED",2,(const char *const[]){flow,task},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT j.id" EXPIRED_C_PUBLISH
        " AND j.id=$1::uuid AND j.task_id=$2::uuid AND j.workflow_id=$3::uuid"
        " AND j.lease_token IS NOT DISTINCT FROM $4::uuid AND ($5::uuid IS NOT NULL OR " PUBLISH_UNMAPPED ")"
        " FOR UPDATE OF j SKIP LOCKED",5,(const char *const[]){id,task,flow,lease,receipt},&row,error)) goto done;
    if (!vr_db_result_rows(row)) {okay=true;goto done;}
    vr_db_result_free(row);row=NULL;
    if (receipt) {
        if (!vr_db_transaction_query(tx,
            "SELECT w.id FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id WHERE w.id=$1::uuid"
            " AND EXISTS(" PUBLISH_ORIGINAL " AND p.id=$2::uuid FOR UPDATE OF p,i SKIP LOCKED)",
            2,(const char *const[]){flow,receipt},&row,error)) goto done;
        if (!vr_db_result_rows(row)) {okay=true;goto done;}
        vr_db_result_free(row);row=NULL;
    }
    if (!download_settlement_command(tx,
        "UPDATE operation_inbox SET status='unknown',lease_owner=NULL,lease_token=NULL,lease_until=NULL,"
        " last_error='publish ownership expired; external outcome must be verified',updated_at=now()"
        " WHERE id=$1::uuid",1,(const char *const[]){id},true,error)) goto done;
    if (receipt) {
        if (!download_settlement_command(tx,
            "UPDATE publish_jobs SET state='unknown',upload_active=false,lease_owner=NULL,lease_until=NULL,"
            " heartbeat_at=now(),finished_at=COALESCE(finished_at,now()),"
            " response_json=CASE WHEN response_json IS NULL THEN $2::jsonb"
            " WHEN jsonb_typeof(response_json)='object' THEN response_json||jsonb_build_object('previous_response',response_json)||$2::jsonb"
            " ELSE jsonb_build_object('previous_response',response_json)||$2::jsonb END,updated_at=now()"
            " WHERE id=$1::uuid AND state='submitting'",
            2,(const char *const[]){receipt,details},true,error) ||
            !download_settlement_command(tx,
            "UPDATE operation_inbox SET status='completed',"
            " result_json=CASE WHEN result_json IS NULL THEN $2::jsonb"
            " ELSE jsonb_build_object('previous_result',result_json)||$2::jsonb END,"
            " completed_at=now(),lease_owner=NULL,lease_until=NULL,updated_at=now()"
            " WHERE operation_key='publish-job:'||$1 AND runtime_engine='python'"
            " AND status='processing' AND lease_owner='rust-v2'",
            2,(const char *const[]){receipt,details},true,error) ||
            (batch && !vr_publish_batch_reconcile_native(tx,task,batch,error)) ||
            !download_settlement_command(tx,
            "UPDATE tasks SET status='failed'::task_status,error_code='PUBLISH_OUTCOME_UNKNOWN',"
            " error_message='Bilibili outcome uncertain: verify the archive on the platform before retry',updated_at=now()"
            " WHERE id=$1::uuid AND runtime_owner='rust' AND status=$2::task_status",
            2,(const char *const[]){task,batch?"failed":"publishing"},true,error)) goto done;
    }
    if (!download_settlement_command(tx,
        "UPDATE vr2_workflows SET state='unknown',last_error='publish outcome unconfirmed',updated_at=now()"
        " WHERE id=$1::uuid AND state='running'",
        1,(const char *const[]){flow},true,error) ||
        !download_settlement_command(tx,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'publish.unknown',jsonb_build_object('reason','lease_expired'))",
        2,(const char *const[]){flow,id},true,error)) goto done;
    okay=vr_db_transaction_commit(tx,error);tx=NULL;
    *changed=okay;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

bool vr_worker_quarantine_publish_scoped(vr_db_pool *database,unsigned long *changed,
                                         unsigned long *deferred,vr_error *error) {
    vr_db_transaction *scan=NULL;
    vr_db_result *rows=NULL;
    char ids[100][6][37];
    bool okay=false;
    if (!database || !changed || !deferred || changed==deferred || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid publish quarantine arguments");
        return false;
    }
    *changed=0;*deferred=0;
    /* Rank unsupported bindings last so a backlog cannot hide later work. */
    if (!vr_db_transaction_begin_read_only(database,&scan,error) || !worker_exhausted_limits(scan,error) ||
        !vr_db_transaction_query(scan,
        "WITH candidates AS (SELECT j.id,j.task_id,j.workflow_id,j.lease_token,t.active_publish_batch_id,"
        " (" PUBLISH_ORIGINAL ") AS receipt," PUBLISH_UNMAPPED " AS unmapped,j.updated_at" EXPIRED_C_PUBLISH ")"
        " SELECT id,task_id,workflow_id,lease_token,active_publish_batch_id,receipt,unmapped FROM candidates"
        " ORDER BY (receipt IS NOT NULL OR unmapped) DESC,updated_at,id LIMIT 100",0,NULL,&rows,error)) goto done;
    const size_t count=vr_db_result_rows(rows);
    if (count>100U || vr_db_result_columns(rows)!=7U) {
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid publish quarantine candidates");goto done;
    }
    size_t eligible=0;
    for (size_t i=0;i<count;++i) {
        const char *unmapped=vr_db_result_value(rows,i,6U,NULL);
        if (vr_db_result_is_null(rows,i,5U) && (!unmapped || strcmp(unmapped,"t"))) {
            ++*deferred;
            continue;
        }
        for (size_t j=0;j<6U;++j) {
            bool is_null=false;
            if (!failure_cell_copy(rows,i,j,ids[eligible][j],sizeof(ids[eligible][j]),j>=3U,&is_null) ||
                (!is_null && strlen(ids[eligible][j])!=36U)) {
                vr_error_set(error,VR_ERROR_INTERNAL,"invalid publish quarantine identity");goto done;
            }
        }
        ++eligible;
    }
    vr_db_result_free(rows);rows=NULL;
    const bool scanned=vr_db_transaction_commit(scan,error);scan=NULL;
    if (!scanned) goto done;
    for (size_t i=0;i<eligible;++i) {
        bool updated=false;
        if (!worker_quarantine_publish_one(database,ids[i][0],ids[i][1],ids[i][2],
            *ids[i][3]?ids[i][3]:NULL,*ids[i][4]?ids[i][4]:NULL,*ids[i][5]?ids[i][5]:NULL,
            &updated,error)) goto done;
        if (updated) ++*changed;
    }
    vr_error_clear(error);okay=true;
done:
    vr_db_result_free(rows);
    if (scan) vr_db_transaction_rollback(scan);
    return okay;
}

#undef EXPIRED_C_PUBLISH
#undef PUBLISH_ORIGINAL
#undef PUBLISH_UNMAPPED

static bool reconcile_exhausted(vr_db_pool *database, const char *scope,
                                unsigned long limit,unsigned long *changed,vr_error *error) {
    vr_db_transaction *scan=NULL;
    vr_db_result *candidates=NULL;
    bool okay=false;
    if (!database || !changed || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid exhausted-job reconciliation arguments");
        return false;
    }
    *changed=0UL;
    const bool subtitle_scope=!strcmp(scope,"subtitle");
    static const char subtitles[]="SELECT j.id::text,j.task_id::text,j.workflow_id::text"
        SUBTITLE_EXHAUSTED_SCOPE("") " ORDER BY j.updated_at,j.id LIMIT 100";
    static const char other[]=
        "SELECT j.id::text,j.task_id::text,j.workflow_id::text FROM vr2_jobs j"
        " JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE t.runtime_owner='rust' AND t.status<>'canceled'::task_status"
        " AND w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing'"
        " AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)))"
        " AND w.generation=j.generation AND j.stage<>'publish' AND j.attempts>=j.max_attempts"
        " AND (($1='all' AND j.stage<>'subtitle') OR ($1='download' AND " VR_DOWNLOAD_RESIDENT_SCOPE ")"
        " OR ($1='youdub' AND " YOUDUB_EXHAUSTED_SCOPE ")"
        " OR ($1='render' AND j.stage='render' AND w.task_id=j.task_id AND t.stopped_status IS NULL"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer"
        " WHERE newer.task_id=j.task_id AND newer.generation>w.generation)))"
        " AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))"
        " ORDER BY j.updated_at,j.id LIMIT 100";
    if (!vr_db_transaction_begin_read_only(database,&scan,error) || !worker_exhausted_limits(scan,error)) goto done;
    if (subtitle_scope) {
        if (!vr_db_transaction_query(scan,"SELECT j.id::text" SUBTITLE_EXHAUSTED_PARENT
            " AND NOT " SUBTITLE_MIRROR_SCOPE("") " ORDER BY j.updated_at,j.id LIMIT 100",
            0,NULL,&candidates,error)) goto done;
        for (size_t i=0;i<vr_db_result_rows(candidates);++i)
            fprintf(stderr,"subtitle exhaustion held: mirror ownership or active lease conflict (%s)\n",
                vr_db_result_value(candidates,i,0,NULL));
        vr_db_result_free(candidates);candidates=NULL;
    }
    if (!vr_db_transaction_query(scan,subtitle_scope?subtitles:other,subtitle_scope?0:1,
                                  subtitle_scope?NULL:(const char *const[]){scope},&candidates,error)) goto done;
    if (vr_db_result_columns(candidates)!=3U || vr_db_result_rows(candidates)>100U) {
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid exhausted job candidates");goto done;
    }
    /* Release the scan's connection before per-candidate transactions. */
    char identities[100][3][37];
    const size_t count=vr_db_result_rows(candidates);
    for (size_t i=0U;i<count;++i) {
        for (size_t column=0U;column<3U;++column) {
            size_t length=0;
            const char *value=vr_db_result_value(candidates,i,column,&length);
            if (!value || length!=36U) {
                vr_error_set(error,VR_ERROR_INTERNAL,"invalid exhausted job identity");goto done;
            }
            memcpy(identities[i][column],value,length);
            identities[i][column][length]='\0';
        }
    }
    vr_db_result_free(candidates);candidates=NULL;
    const bool scanned=vr_db_transaction_commit(scan,error);
    scan=NULL;
    if (!scanned) goto done;
    /* Stop on the first failure: don't spend another lock/statement timeout
     * for each remaining candidate before the resident can attempt a claim. */
    for (size_t i=0U;i<count && *changed<limit;++i) {
        bool updated=false;
        if (!worker_reconcile_exhausted_one(database,identities[i][0],identities[i][1],
                                           identities[i][2],scope,&updated,error)) goto done;
        if (updated) ++*changed;
    }
    vr_error_clear(error);okay=true;
done:
    vr_db_result_free(candidates);
    if (scan) vr_db_transaction_rollback(scan);
    return okay;
}

bool vr_worker_reconcile_exhausted(vr_db_pool *database, unsigned long *changed, vr_error *error) {
    unsigned long subtitles=0,other=0;
    if (!database || !changed || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid exhausted-job reconciliation arguments");return false;
    }
    if (!reconcile_exhausted(database,"subtitle",100UL,&subtitles,error)) return false;
    const bool okay=subtitles==100UL || reconcile_exhausted(database,"all",100UL-subtitles,&other,error);
    *changed=subtitles+other;
    return okay;
}

bool vr_worker_reconcile_exhausted_downloads(vr_db_pool *database, unsigned long *changed,
                                             vr_error *error) {
    return reconcile_exhausted(database, "download", 100UL, changed, error);
}

bool vr_worker_reconcile_exhausted_subtitles(vr_db_pool *database, unsigned long *changed,
                                             vr_error *error) {
    return reconcile_exhausted(database, "subtitle", 100UL, changed, error);
}

bool vr_worker_reconcile_exhausted_renders(vr_db_pool *database, unsigned long *changed,
                                          vr_error *error) {
    return reconcile_exhausted(database, "render", 100UL, changed, error);
}

bool vr_worker_reconcile_exhausted_youdub(vr_db_pool *database, unsigned long *changed,
                                          vr_error *error) {
    return reconcile_exhausted(database, "youdub", 100UL, changed, error);
}

bool vr_render_settle_failed(vr_db_pool *database, const char *job_id,
                             const char *execution_id, const char *error,
                             size_t error_length, int *status) {
    static const char gate_sql[] =
        "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))";
    static const char peek_sql[] =
        "SELECT task_id::text,workflow_id::text,stage FROM operation_inbox"
        " WHERE id=$1::uuid AND runtime_engine='rust-v2'";
    static const char task_lock_sql[] =
        "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock_sql[] =
        "SELECT state FROM pipeline_runs WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND engine='rust-v2' FOR UPDATE";
    static const char job_lock_sql[] =
        "SELECT j.status,j.external_ticket,j.stage,COALESCE(j.last_error=left($4::text,1000),false)::text,"
        " w.current_stage IS DISTINCT FROM j.stage" VR_RENDER_JOB_PARENT
        " AND (j.status='failed' OR (j.status='awaiting'" VR_RENDER_CURRENT_PARENT ")) FOR UPDATE OF j";
    static const char receipt_sql[] =
        "SELECT EXISTS(SELECT 1 FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id"
        " WHERE e.job_id=$1::uuid AND e.id::text=$2 AND e.runtime_engine='rust-v2'"
        " AND e.task_id=j.task_id AND e.workflow_id=j.workflow_id AND (e.mode='dub_burn_in')=(j.stage='dubbing')"
        " AND e.state='failed' FOR UPDATE OF e)";
    static const char job_update_sql[] =
        "UPDATE operation_inbox SET status='failed',last_error=left($1::text,1000),"
        " finished_at=now(),updated_at=now() WHERE id=$2::uuid"
        " AND runtime_engine='rust-v2'";
    static const char workflow_update_sql[] =
        "UPDATE pipeline_runs SET state='failed',error_message=left($1::text,1000),"
        " updated_at=now() WHERE id=$2::uuid AND engine='rust-v2' AND state='running'"
        " AND current_stage=$3 AND generation=(SELECT generation FROM operation_inbox WHERE id=$4::uuid)";
    static const char task_update_sql[] =
        "UPDATE tasks SET status='failed'::task_status,error_code='V2_REMOTE_RENDER_FAILED',"
        " error_message=left($1::text,1000),updated_at=now() WHERE id=$2::uuid"
        " AND status NOT IN ('canceled'::task_status,'published'::task_status)";
    static const char event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$2::uuid,$3::uuid,'render.remote_failed',"
        " jsonb_build_object('error',left($1::text,1000)))";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_error db_error;
    char task_id[37];
    char workflow_id[37];
    char peek_stage[48];
    char flow_state[48];
    char job_state[48];
    char job_stage[48];
    char external_ticket[1100];
    char last_error_matches[16];
    bool is_null = false;
    bool valid_receipt = false;
    bool succeeded = false;
    int code = 500;
    const char *parameters[4];

    if (!vr_db_transaction_begin(database, &transaction, &db_error)) goto done;
    if (!vr_db_transaction_query(transaction, gate_sql, 0, NULL,
                                 &result, &db_error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = job_id;
    if (!vr_db_transaction_query(transaction, peek_sql, 1, parameters,
                                 &result, &db_error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !failure_cell_copy(result, 0U, 0U, task_id, sizeof(task_id),
                           false, &is_null) ||
        !failure_cell_copy(result, 0U, 1U, workflow_id, sizeof(workflow_id),
                           false, &is_null) ||
        !failure_cell_copy(result, 0U, 2U, peek_stage, sizeof(peek_stage),
                           false, &is_null)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(peek_stage, "render") != 0 && strcmp(peek_stage, "dubbing") != 0) {
        code = 422;
        goto done;
    }
    parameters[0] = task_id;
    if (!vr_db_transaction_query(transaction, task_lock_sql, 1, parameters,
                                 &result, &db_error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = workflow_id;
    parameters[1] = task_id;
    if (!vr_db_transaction_query(transaction, workflow_lock_sql, 2, parameters,
                                 &result, &db_error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !failure_cell_copy(result, 0U, 0U, flow_state, sizeof(flow_state),
                           false, &is_null)) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = job_id;
    parameters[1] = task_id;
    parameters[2] = workflow_id;
    parameters[3] = error;
    if (!vr_db_transaction_query(transaction, job_lock_sql, 4, parameters,
                                 &result, &db_error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !failure_cell_copy(result, 0U, 0U, job_state, sizeof(job_state),
                           false, &is_null) ||
        !failure_cell_copy(result, 0U, 1U, external_ticket,
                           sizeof(external_ticket), true, &is_null) ||
        !failure_cell_copy(result, 0U, 2U, job_stage, sizeof(job_stage),
                           false, &is_null) ||
        !failure_cell_copy(result, 0U, 3U, last_error_matches,
                           sizeof(last_error_matches), false, &is_null)) {
        code = 409;
        goto done;
    }
    const bool independent = strcmp(vr_db_result_value(result, 0U, 4U, NULL), "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (strcmp(job_stage, peek_stage) != 0) {
        code = 409;
        goto done;
    }
    parameters[0] = job_id;
    parameters[1] = execution_id;
    if (!failure_tx_boolean(transaction, receipt_sql, 2, parameters, &valid_receipt)) goto done;
    if (!valid_receipt) {
        code = 409;
        goto done;
    }
    if (strcmp(external_ticket, execution_id) == 0 &&
        strcmp(job_state, "failed") == 0 && (independent || strcmp(flow_state, "failed") == 0) &&
        strcmp(last_error_matches, "true") == 0) {
        if (!vr_db_transaction_commit(transaction, &db_error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        succeeded = true;
        code = 200;
        goto done;
    }
    if (strcmp(external_ticket, execution_id) != 0 ||
        strcmp(job_state, "awaiting") != 0 || strcmp(flow_state, "running") != 0) {
        code = 409;
        goto done;
    }
    parameters[0] = error;
    parameters[1] = job_id;
    if (!failure_tx_command(transaction, job_update_sql, 2, parameters, true)) goto done;
    /* Like a local parallel P2, a side branch cannot fail the P1 cursor. */
    if (!independent &&
        (!failure_tx_command(transaction, workflow_update_sql, 4,
                             (const char *const[]){error, workflow_id, peek_stage, job_id}, true) ||
         !failure_tx_command(transaction, task_update_sql, 2,
                             (const char *const[]){error, task_id}, false) ||
         !failure_record_queue_error(transaction, task_id, peek_stage,
                                     error, error_length, NULL))) goto done;
    if (!failure_tx_command(transaction, event_sql, 3,
                            (const char *const[]){error, workflow_id, job_id}, true)) {
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, &db_error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = true;
    code = 200;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    if (status != NULL) *status = succeeded ? 200 : code;
    return succeeded;
}

int vr_worker_execution_fail(vr_db_pool *database, const char *execution_id,
                             const char *credential_hash, const char *body,
                             size_t body_length, char **response) {
    static const char lock_sql[] =
        "SELECT e.fence_token,e.state,e.attempt,e.job_id::text,e.uploaded_asset_id::text,"
        " COALESCE(e.lease_until>clock_timestamp(),false)::text"
        " FROM render_executions e JOIN render_workers w ON w.id=e.worker_id"
        " WHERE e.id=$3::uuid AND e.runtime_engine=$2"
        " AND w.runtime_engine=$2 AND w.enabled AND w.credential_revoked_at IS NULL"
        " AND w.credential_hash=$1 FOR UPDATE OF e";
    static const char stop_update_sql[] =
        "UPDATE render_executions SET lease_until=NULL,updated_at=now()"
        " WHERE id=$1::uuid RETURNING jsonb_build_object('id',id,'render_job_id',job_id,"
        " 'worker_id',worker_id,'attempt',attempt,'fence_token',COALESCE(fence_token,''),"
        " 'state',state,'transfer_mode','http','progress',progress,'lease_until',lease_until,"
        " 'render_spec',render_spec)::text";
    static const char failure_update_sql[] =
        "UPDATE render_executions SET state=CASE WHEN $2::boolean THEN 'queued' ELSE 'failed' END,"
        " worker_id=CASE WHEN $2::boolean THEN NULL ELSE worker_id END,"
        " fence_token=CASE WHEN $2::boolean THEN NULL ELSE fence_token END,lease_until=NULL,"
        " error_message=left($3::text,1000),updated_at=now(),"
        " finished_at=CASE WHEN $2::boolean THEN NULL ELSE now() END WHERE id=$1::uuid"
        " RETURNING jsonb_build_object('id',id,'render_job_id',job_id,'worker_id',worker_id,"
        " 'attempt',attempt,'fence_token',COALESCE(fence_token,''),'state',state,"
        " 'transfer_mode','http','progress',progress,'lease_until',lease_until,"
        " 'render_spec',render_spec)::text";
    vr_json_document *document = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_error error;
    const char *fence;
    const char *detail;
    size_t fence_length = 0U;
    size_t detail_length = 0U;
    size_t trim_start = 0U;
    size_t trim_length = 0U;
    bool retryable = true;
    bool is_null = false;
    bool will_retry;
    char state[32];
    char attempt_text[32];
    char job_id[37];
    char lease_live[16];
    long attempt;
    char *attempt_end = NULL;
    char *detail_copy = NULL;
    char *json = NULL;
    size_t json_length = 0U;
    int code = 422;
    bool committed = false;

    if (response == NULL) return 422;
    *response = NULL;
    if (database == NULL || execution_id == NULL || credential_hash == NULL ||
        body == NULL ||
        !vr_json_parse(body, body_length, 2U * 1024U * 1024U,
                       &document, &error) || !vr_json_root_is_object(document)) {
        goto done;
    }
    if (!vr_json_object_string(document, "fence_token", &fence, &fence_length) ||
        memchr(fence, '\0', fence_length) != NULL ||
        !vr_json_object_string(document, "error", &detail, &detail_length) ||
        detail_length > VR_WORKER_FAILURE_ERROR_LIMIT ||
        memchr(detail, '\0', detail_length) != NULL ||
        !vr_management_trim_unicode_space(detail, detail_length,
                                           &trim_start, &trim_length) ||
        trim_length == 0U ||
        (vr_json_object_has(document, "retryable") &&
         !vr_json_object_bool(document, "retryable", &retryable))) {
        goto done;
    }
    (void)trim_start;
    detail_copy = malloc(detail_length + 1U);
    if (detail_copy == NULL) {
        code = 500;
        goto done;
    }
    memcpy(detail_copy, detail, detail_length);
    detail_copy[detail_length] = '\0';
    if (!vr_db_transaction_begin(database, &transaction, &error) ||
        !vr_db_transaction_query(transaction, lock_sql, 3,
                                 (const char *const[]){credential_hash, "rust-v2", execution_id},
                                 &result, &error)) {
        code = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U) {
        code = 401;
        goto done;
    }
    const char *saved_fence = vr_db_result_value(result, 0U, 0U, NULL);
    const char *saved_state = vr_db_result_value(result, 0U, 1U, NULL);
    size_t saved_fence_length = 0U;
    if (saved_fence != NULL) {
        (void)vr_db_result_value(result, 0U, 0U, &saved_fence_length);
    }
    if (!failure_cell_copy(result, 0U, 1U, state, sizeof(state), false,
                           &is_null) ||
        !failure_cell_copy(result, 0U, 2U, attempt_text, sizeof(attempt_text),
                           false, &is_null) ||
        !failure_cell_copy(result, 0U, 3U, job_id, sizeof(job_id), false,
                           &is_null) ||
        !failure_cell_copy(result, 0U, 5U, lease_live, sizeof(lease_live),
                           false, &is_null)) {
        code = 500;
        goto done;
    }
    (void)saved_state;
    /* Rust is_fence requires a nonempty stored fence. Constant-time equality
     * alone treats two zero-length values as equal; such a row must never
     * authorize a retry, terminal failure, or stop acknowledgment. */
    bool fence_matches = saved_fence != NULL && saved_fence_length != 0U &&
        saved_fence_length == fence_length &&
        vr_crypto_constant_time_equal((const unsigned char *)saved_fence,
                                      (const unsigned char *)fence,
                                      fence_length);
    if (strcmp(state, "canceled") == 0 || strcmp(state, "paused") == 0) {
        if (!fence_matches) {
            code = 409;
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_query(transaction, stop_update_sql, 1,
                                     (const char *const[]){execution_id},
                                     &result, &error) ||
            !failure_copy_json(result, &json, &json_length)) {
            code = 500;
            goto done;
        }
        if (!vr_db_transaction_commit(transaction, &error)) {
            transaction = NULL;
            code = 500;
            goto done;
        }
        transaction = NULL;
        committed = true;
        code = 200;
        goto done;
    }
    if ((strcmp(state, "running") != 0 && strcmp(state, "uploading") != 0) ||
        !fence_matches || strcmp(lease_live, "true") != 0) {
        code = 409;
        goto done;
    }
    if (!vr_db_result_is_null(result, 0U, 4U)) {
        code = 409;
        goto done;
    }
    errno = 0;
    attempt = strtol(attempt_text, &attempt_end, 10);
    if (errno != 0 || attempt_end == attempt_text || *attempt_end != '\0' ||
        attempt < 0L || attempt > (long)INT_MAX) {
        code = 500;
        goto done;
    }
    will_retry = retryable && attempt < 5L;
    vr_db_result_free(result);
    result = NULL;
    /* The execution was locked first for stop acknowledgement. Never wait
     * for a parent that may itself be waiting for that execution. */
    if (!vr_db_transaction_query(transaction,
            "SELECT j.id FROM render_executions e JOIN operation_inbox j ON j.id=e.job_id"
            " JOIN pipeline_runs w ON w.id=j.workflow_id AND w.task_id=j.task_id JOIN tasks t ON t.id=j.task_id"
            " WHERE e.id=$1::uuid AND e.task_id=j.task_id AND e.workflow_id=w.id AND w.engine='rust-v2'"
            " AND j.runtime_engine='rust-v2' AND j.status='awaiting' AND j.external_ticket=e.id::text"
            " AND j.stage=CASE WHEN e.mode='dub_burn_in' THEN 'dubbing' ELSE 'render' END"
            VR_RENDER_CURRENT_PARENT " FOR UPDATE OF t,w,j SKIP LOCKED",
            1, (const char *const[]){execution_id}, &result, &error)) {
        code = 500;
        goto done;
    }
    if (vr_db_result_rows(result) != 1U) {
        code = 409;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, failure_update_sql, 3,
                                 (const char *const[]){execution_id,
                                     will_retry ? "true" : "false", detail_copy},
                                 &result, &error) ||
        !failure_copy_json(result, &json, &json_length)) {
        code = 500;
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, &error)) {
        transaction = NULL;
        code = 500;
        goto done;
    }
    transaction = NULL;
    committed = true;
    if (!will_retry) {
        int scheduler_status = 500;
        if (!vr_render_settle_failed(database, job_id, execution_id, detail_copy,
                                     detail_length, &scheduler_status)) {
            code = scheduler_status;
            goto done;
        }
    }
    code = 200;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(detail_copy);
    if (code == 200 && committed && json != NULL) {
        *response = json;
        json = NULL;
    }
    free(json);
    return code;
}

/* B137 opt-in only: reuse the original queue pause ledger in the same
 * verified Bili terminal transaction. No existing caller changed. */
bool vr_worker_record_bili_publish_failure_draft(vr_db_transaction *tx,const char *task,const char *flow,
    const char *job,const char *lease,const char *generation,const char *marker,const char *message,bool *triggered,vr_error *e){
#ifdef VR_BILI_PRODUCTION_WORKER
    bool current=false;
    if(tx&&task&&flow&&job&&lease&&generation&&marker&&!strcmp(marker,lease)&&message&&*message&&strlen(message)<=8192U&&triggered&&
       failure_tx_boolean(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE id=$1::uuid AND task_id=$2::uuid"
         " AND workflow_id=$3::uuid AND generation=$4::integer AND runtime_engine='rust-v2' AND stage='publish' AND status='running'"
         " AND lease_owner='c-bilibili-v1' AND lease_token=$5::uuid AND lease_until>clock_timestamp())",
         5,(const char *const[]){job,task,flow,generation,lease},&current)&&current&&
       failure_record_queue_error(tx,task,"publish",message,strlen(message),triggered))return true;
#elif defined(VR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER) && VR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER == 1
    if(tx&&task&&flow&&job&&lease&&generation&&marker&&message&&*message&&strlen(message)<=8192U&&triggered){
        const char *paths[][2]={{"/proc/self/ns/net","/proc/1/ns/net"},{"/proc/self/ns/mnt","/proc/1/ns/mnt"}};
        for(size_t i=0;i<2;i++){
            char a[128],b[128];ssize_t n=readlink(paths[i][0],a,sizeof(a)),m=readlink(paths[i][1],b,sizeof(b));
            if(n<=0||m<=0||n>=(ssize_t)sizeof(a)||m>=(ssize_t)sizeof(b)||(n==m&&!memcmp(a,b,(size_t)n)))goto held;
        }
        bool current=false;
        if(failure_tx_boolean(tx,"SELECT current_database()='postgres' AND inet_server_addr() IS NULL"
            " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b137.synthetic.bili-worker' AND value_json=to_jsonb($6::uuid::text))"
            " AND EXISTS(SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=t.id"
            " WHERE t.id=$1::uuid AND t.runtime_owner='rust' AND t.status='publishing' AND t.stopped_status IS NULL"
            " AND w.id=$2::uuid AND w.generation=$5::integer AND w.state='running' AND w.current_stage='publish'"
            " AND j.id=$3::uuid AND j.generation=$5::integer AND j.stage='publish' AND j.state='running'"
            " AND j.lease_token=$4::uuid AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp())",
            6,(const char *const[]){task,flow,job,lease,generation,marker},&current)&&current&&
            failure_record_queue_error(tx,task,"publish",message,strlen(message),triggered))return true;
    }
held:
#else
    (void)tx;(void)task;(void)flow;(void)job;(void)lease;(void)generation;(void)marker;(void)message;(void)triggered;
#endif
    vr_error_set(e,VR_ERROR_CONFLICT,"%s","Bilibili publish repeat-error transaction is not qualified");return false;
}
