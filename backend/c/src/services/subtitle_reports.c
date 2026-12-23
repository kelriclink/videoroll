#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_reports.h"
#include "videoroll/subtitle_context_memory.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"

#include <stdlib.h>
#include <string.h>

#define REPORT_MAX_BYTES (2U * 1024U * 1024U)
#define RESPONSE_MAX_BYTES (4U * 1024U * 1024U)

static bool stopped(const atomic_bool *cancelled) {
    return cancelled != NULL && atomic_load(cancelled);
}
static int report_error(char **out, int status, const char *detail) {
    vr_json_document *doc = NULL;
    vr_error ignored;
    size_t n;
    free(*out);
    *out = NULL;
    if (!vr_json_parse("{}", 2U, 2U, &doc, &ignored) ||
        !vr_json_object_set_string(doc, "detail", detail, strlen(detail), &ignored) ||
        !vr_json_write(doc, out, &n, &ignored)) {
        free(*out);
        *out = NULL;
        status = 500;
    }
    vr_json_document_free(doc);
    return status;
}

/* serde_json default parser rejects more than 127 nested containers.
 * Ignore bracket-like characters inside strings; leave syntax to yyjson. */
static bool report_depth_ok(const char *raw, size_t n) {
    unsigned int depth = 0U;
    bool quoted = false, escaped = false;
    for (size_t i = 0U; i < n; ++i) {
        const char ch = raw[i];
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
        } else if (ch == '"') quoted = true;
        else if (ch == '{' || ch == '[') {
            if (++depth > 127U) return false;
        } else if (ch == '}' || ch == ']') {
            if (depth == 0U) return false;
            --depth;
        }
    }
    return true;
}

/* Common original read_job_report, including safe storage key and JSON depth. */
static int load_report_document(const char *root,const char *key,const atomic_bool *cancelled,
                                vr_json_document **report,char **out,vr_error *error) {
    char *raw=NULL;size_t raw_n=0U;
    *report=NULL;
    const char *detail = "internal server error";
    int status = 500;
    if (stopped(cancelled)) {
        status = 503; detail = "subtitle report interrupted"; goto done;
    }
    if (!vr_storage_read_file(root, key, REPORT_MAX_BYTES, &raw, &raw_n, error)) {
        if (error->code == VR_ERROR_NOT_FOUND) {
            status = 404; detail = "resource not found: artifact not found";
        } else if (error->code == VR_ERROR_INVALID_ARGUMENT) {
            status = 400;
            if (strcmp(error->message, "storage file exceeds the read budget") == 0)
                detail = "invalid input: subtitle JSON artifact exceeds 2 MiB";
            else if (strcmp(error->message, "symbolic link in storage path") == 0)
                detail = "invalid input: symbolic link in storage path";
            else detail = "invalid input: invalid storage key";
        }
        goto done;
    }
    if (stopped(cancelled)) {
        status = 503; detail = "subtitle report interrupted"; goto done;
    }
    if (!report_depth_ok(raw, raw_n) ||
        !vr_json_parse(raw, raw_n, REPORT_MAX_BYTES, report, error)) {
        status = 400; detail = "invalid input: subtitle artifact JSON invalid"; goto done;
    }
    status=200;
done:
    free(raw);
    if (status!=200) {
        vr_json_document_free(*report);*report=NULL;
        return report_error(out,status,detail);
    }
    return 200;
}

static int quality_artifact(const char *root,const char *job_id,const char *key,
                             const atomic_bool *cancelled,char **out,vr_error *error) {
    vr_json_document *prefix=NULL,*report=NULL;
    char *canonical=NULL,*head=NULL;
    size_t canonical_n=0U,head_n=0U;
    int status=load_report_document(root,key,cancelled,&report,out,error);
    if (status!=200) return status;
    status=500;const char *detail="internal server error";
    /* Original decodes an opaque Value; duplicate last, any JSON root. */
    if (!vr_json_write_canonical(report, RESPONSE_MAX_BYTES, &canonical, &canonical_n, error)) goto done;
    if (!vr_json_parse("{}", 2U, 2U, &prefix, error) ||
        !vr_json_object_set_string(prefix, "job_id", job_id, strlen(job_id), error) ||
        !vr_json_object_set_bool(prefix, "available", true, error) ||
        !vr_json_object_set_string(prefix, "key", key, strlen(key), error) ||
        !vr_json_write(prefix, &head, &head_n, error)) goto done;
    static const char field[] = ",\"report\":";
    if (head_n < 2U || head[head_n - 1U] != '}' ||
        head_n + sizeof(field) + canonical_n > RESPONSE_MAX_BYTES) {
        status = 503; detail = "subtitle report exceeds response budget"; goto done;
    }
    *out = malloc(head_n + sizeof(field) + canonical_n + 1U);
    if (*out == NULL) goto done;
    memcpy(*out, head, head_n - 1U);
    size_t used = head_n - 1U;
    memcpy(*out + used, field, sizeof(field) - 1U);
    used += sizeof(field) - 1U;
    memcpy(*out + used, canonical, canonical_n);
    used += canonical_n;
    (*out)[used++] = '}';
    (*out)[used] = '\0';
    status = 200;
done:
    free(canonical); free(head);
    vr_json_document_free(prefix); vr_json_document_free(report);
    return status == 200 ? status : report_error(out, status, detail);
}

static int no_report(const char *job_id, char **out, vr_error *error) {
    vr_json_document *doc = NULL;
    size_t n;
    const bool okay = vr_json_parse("{}", 2U, 2U, &doc, error) &&
           vr_json_object_set_bool(doc, "available", false, error) &&
           vr_json_object_set_string(doc, "job_id", job_id, strlen(job_id), error) &&
           vr_json_object_set_null(doc, "report", error) &&
           vr_json_write(doc, out, &n, error);
    vr_json_document_free(doc);
    return okay ? 200 : report_error(out, 500, "internal server error");
}

static int quality_native(const char *job_id,bool succeeded,const char *raw,size_t raw_n,
                          char **out,vr_error *error) {
    vr_json_document *receipt=NULL,*body=NULL;
    size_t n;
    int status=500;
    if (raw==NULL) return no_report(job_id,out,error);
    /* Rust decodes the entire receipt first, even when status/report is
     * unavailable. Reject malformed or unrepresentable ignored fields too. */
    if (!report_depth_ok(raw,raw_n) ||
        !vr_json_parse(raw,raw_n,RESPONSE_MAX_BYTES,&receipt,error)) goto done;
    vr_json_value quality=vr_json_object_get_last_value(receipt,vr_json_root_value(receipt),"subtitle_quality");
    if (!succeeded || !vr_json_value_is_object(receipt,quality)) {
        status=no_report(job_id,out,error);goto done;
    }
    if (!vr_json_parse("{}",2U,2U,&body,error) ||
        !vr_json_object_set_bool(body,"available",true,error) ||
        !vr_json_object_set_string(body,"job_id",job_id,strlen(job_id),error) ||
        !vr_json_object_copy_value(body,"report",receipt,quality,error) ||
        !vr_json_write(body,out,&n,error)) goto done;
    if (n>RESPONSE_MAX_BYTES) status=503;
    else status=200;
done:
    vr_json_document_free(receipt);vr_json_document_free(body);
    if (status!=200) return report_error(out,status,status==503?
        "subtitle report exceeds response budget":"internal server error");
    return status;
}

static int context_artifact(const char *root,const char *job_id,const char *key,
                             const atomic_bool *cancelled,char **out,vr_error *error) {
    vr_json_document *report=NULL;
    if (key!=NULL) {
        int status=load_report_document(root,key,cancelled,&report,out,error);
        if (status!=200) return status;
    }
    bool okay=vr_subtitle_context_response(report,job_id,key,out,error);
    vr_json_document_free(report);
    return okay?200:report_error(out,500,"internal server error");
}

static int legacy_report(const char *root,const char *job_id,const char *raw,size_t raw_n,
                          bool context_mode,const atomic_bool *cancelled,char **out,vr_error *error) {
    vr_json_document *request=NULL;
    char *key=NULL;size_t length,begin,trimmed;
    const char *text;
    int status=500;
    if (!report_depth_ok(raw,raw_n) ||
        !vr_json_parse(raw,raw_n,RESPONSE_MAX_BYTES,&request,error)) goto done;
    vr_json_value artifacts=vr_json_object_get_last_value(request,vr_json_root_value(request),"artifacts");
    vr_json_value field=vr_json_object_get_last_value(request,artifacts,
        context_mode?"translation_context_key":"subtitle_quality_key");
    if (vr_json_value_is_string(request,field,&text,&length)) {
        if (!vr_management_trim_unicode_space(text,length,&begin,&trimmed)) goto done;
        if (trimmed!=0U) {
            if (!vr_storage_key_valid(text+begin,trimmed)) {
                status=report_error(out,400,"invalid input: invalid storage key");goto done;
            }
            key=strndup(text+begin,trimmed);
            if (key==NULL) goto done;
        }
    }
    status=context_mode?context_artifact(root,job_id,key,cancelled,out,error):
        key==NULL?no_report(job_id,out,error):quality_artifact(root,job_id,key,cancelled,out,error);
done:
    vr_json_document_free(request);free(key);
    if (status==500 && *out==NULL) return report_error(out,500,"internal server error");
    return status;
}

static int read_report(vr_db_pool *db,pthread_mutex_t *db_lane,
                        const char *storage_root,const char *task_id,bool context_mode,
                        const atomic_bool *cancelled,char **response,vr_error *error) {
    if (response == NULL) return 500;
    *response = NULL;
    if (db == NULL || db_lane == NULL || task_id == NULL || error == NULL) {
        return report_error(response, 500, "internal server error");
    }
    if (stopped(cancelled)) return report_error(response, 503, "subtitle report interrupted");
    if (pthread_mutex_lock(db_lane) != 0) return report_error(response, 500, "internal server error");

    /* vr2_jobs is a rust-v2-only view of operation_inbox. A newer legacy
     * subtitle_jobs row shadows native receipt. No generation inference. */
    static const char native_sql[] =
        "WITH newest AS (SELECT j.id,j.state,j.result FROM vr2_jobs j JOIN tasks t ON t.id=j.task_id "
        "WHERE j.task_id=$1::uuid AND j.stage='subtitle' AND t.runtime_owner='rust' "
        "AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=j.task_id AND s.created_at>j.created_at) "
        "ORDER BY j.created_at DESC,j.id DESC LIMIT 1) "
        "SELECT id::text,state::text,result IS NULL,"
        "CASE WHEN octet_length(result::text)<=4194304 THEN result::text END FROM newest";
    const char *params[] = {task_id};
    vr_db_transaction *tx = NULL;
    vr_db_result *rows = NULL;
    char job_id[37] = {0};
    char *receipt_json=NULL;
    bool native_found=false,native_succeeded=false;
    size_t receipt_length=0U,length = 0U;
    const char *value;
    const char *detail = "internal server error";
    int status = 500;
    if (stopped(cancelled)) {
        status = 503; detail = "subtitle report interrupted"; goto db_done;
    }
    if (!vr_db_transaction_begin(db, &tx, error) ||
        !vr_db_transaction_query(tx, "SET LOCAL statement_timeout='3000ms'", 0, NULL, &rows, error)) goto db_done;
    vr_db_result_free(rows); rows = NULL;
    /* GET translation-context never considers native receipts. */
    if (!context_mode && !vr_db_transaction_query(tx,native_sql,1,params,&rows,error)) goto db_done;
    if (!context_mode && vr_db_result_rows(rows)!=0U) {
        native_found=true;
        value=vr_db_result_value(rows,0U,0U,&length);
        if (value==NULL || length!=36U) goto db_done;
        memcpy(job_id,value,length);
        value=vr_db_result_value(rows,0U,1U,&length);
        if (value==NULL) goto db_done;
        native_succeeded=strcmp(value,"succeeded")==0;
        value=vr_db_result_value(rows,0U,2U,&length);
        if (value==NULL) goto db_done;
        if (strcmp(value,"f")==0) {
            value=vr_db_result_value(rows,0U,3U,&receipt_length);
            if (value==NULL) {
                status=503;detail="subtitle report exceeds response budget";goto db_done;
            }
            receipt_json=strndup(value,receipt_length);
            if (receipt_json==NULL) goto db_done;
        } else if (strcmp(value,"t")!=0) goto db_done;
        status=200;
        goto db_done;
    }
    vr_db_result_free(rows); rows = NULL;
    if (!vr_db_transaction_query(tx, "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)",
                                 1, params, &rows, error)) goto db_done;
    value = vr_db_result_value(rows, 0U, 0U, &length);
    if (value == NULL) goto db_done;
    if (strcmp(value, "f") == 0) {
        status = 404; detail = "resource not found: task not found"; goto db_done;
    }
    if (strcmp(value, "t") != 0) goto db_done;
    vr_db_result_free(rows); rows = NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304 "
        "THEN request_json::text END "
        "FROM subtitle_jobs WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC LIMIT 1",
        1, params, &rows, error)) goto db_done;
    if (vr_db_result_rows(rows) == 0U) {
        status = 404; detail = "resource not found: subtitle job not found"; goto db_done;
    }
    value = vr_db_result_value(rows, 0U, 0U, &length);
    if (value == NULL || length != 36U) goto db_done;
    memcpy(job_id, value, length);
    value=vr_db_result_value(rows,0U,1U,&receipt_length);
    if (value==NULL) {
        status=503;detail="subtitle report exceeds response budget";goto db_done;
    }
    receipt_json=strndup(value,receipt_length);
    if (receipt_json==NULL) goto db_done;
    status = 200;
db_done:
    vr_db_result_free(rows);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    (void)pthread_mutex_unlock(db_lane);
    if (status != 200) {
        free(receipt_json);
        return report_error(response, status, detail);
    }
    if (stopped(cancelled)) {
        free(receipt_json);
        return report_error(response, 503, "subtitle report interrupted");
    }
    /* Release DB connection before filesystem traversal and JSON parsing. */
    status=native_found ? quality_native(job_id,native_succeeded,receipt_json,receipt_length,response,error) :
        legacy_report(storage_root,job_id,receipt_json,receipt_length,context_mode,cancelled,response,error);
    free(receipt_json);
    return status;
}

int vr_subtitle_quality_read(vr_db_pool *db,pthread_mutex_t *db_lane,
                             const char *storage_root,const char *task_id,
                             const atomic_bool *cancelled,char **response,vr_error *error) {
    return read_report(db,db_lane,storage_root,task_id,false,cancelled,response,error);
}
int vr_subtitle_translation_context_read(vr_db_pool *db,pthread_mutex_t *db_lane,
                                         const char *storage_root,const char *task_id,
                                         const atomic_bool *cancelled,char **response,vr_error *error) {
    return read_report(db,db_lane,storage_root,task_id,true,cancelled,response,error);
}
