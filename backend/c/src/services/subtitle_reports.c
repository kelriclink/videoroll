#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_reports.h"
#include "videoroll/subtitle_context_memory.h"
#include "videoroll/subtitle_context_delta.h"
#include "videoroll/crypto.h"
#include "videoroll/agent_verification.h"
#include <unicode/utf8.h>
#include <stdio.h>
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

typedef struct {const char *s;size_t n;} report_text;
static vr_json_value report_field(const vr_json_document *doc,vr_json_value object,const char *name) {
    return vr_json_object_get_last_value(doc,object,name);
}
static report_text report_string(const vr_json_document *doc,vr_json_value value) {
    report_text text={"",0U};
    (void)vr_json_value_is_string(doc,value,&text.s,&text.n);
    return text;
}
static bool context_empty(const vr_json_document *doc) {
    vr_json_value root=vr_json_root_value(doc);
    if (report_string(doc,report_field(doc,root,"topic")).n!=0U ||
        report_string(doc,report_field(doc,root,"style_notes")).n!=0U) return false;
    const char *arrays[]={"characters","terminology","ambiguities"};
    for(size_t i=0U;i<3U;++i)
        if (vr_json_value_size(doc,report_field(doc,root,arrays[i]))!=0U) return false;
    return report_field(doc,root,"recent_scene")==NULL;
}
static report_text context_summary(const vr_json_document *body,const vr_json_document *previous) {
    report_text text=report_string(body,report_field(body,vr_json_root_value(body),"summary"));
    if (text.n==0U) text=report_string(previous,report_field(previous,vr_json_root_value(previous),"summary"));
    size_t start=0U,n=0U;
    if (!vr_management_trim_unicode_space(text.s,text.n,&start,&n)) return (report_text){"",0U};
    text.s+=start;text.n=n;
    int32_t at=0;size_t count=0U;
    while(at<(int32_t)n && count<500U) {
        UChar32 cp;U8_NEXT((const uint8_t *)text.s,at,(int32_t)n,cp);
        if (cp<0) break;
        ++count;
    }
    text.n=(size_t)at;return text;
}
static bool new_context_key(const char *task_id,char key[128]) {
    unsigned char uuid[16];
    if (!vr_crypto_random_bytes(uuid,sizeof(uuid))) return false;
    uuid[6]=(unsigned char)((uuid[6]&0x0fU)|0x40U);
    uuid[8]=(unsigned char)((uuid[8]&0x3fU)|0x80U);
    static const char hex[]="0123456789abcdef";
    char simple[33];
    for(size_t i=0U;i<16U;++i) {
        simple[i*2U]=hex[uuid[i]>>4U];simple[i*2U+1U]=hex[uuid[i]&15U];
    }
    simple[32]='\0';
    int n=snprintf(key,128U,"sub/%s/translation_context/manual-%s.json",task_id,simple);
    return n>0 && n<128 && vr_storage_key_valid(key,(size_t)n);
}

static bool context_payload(const vr_json_document *memory,report_text summary,
                            char **raw,size_t *n,vr_error *error) {
    vr_json_document *doc=NULL;
    bool okay=vr_json_parse("{}",2U,2U,&doc,error) &&
        vr_json_object_set_i64(doc,"version",1,error) &&
        vr_json_object_set_string(doc,"summary",summary.s,summary.n,error) &&
        vr_json_object_copy_value(doc,"memory",memory,vr_json_root_value(memory),error) &&
        vr_json_write_pretty(doc,raw,n,error) && *n<=REPORT_MAX_BYTES;
    vr_json_document_free(doc);
    return okay;
}
static bool context_pointer(const vr_json_document *request,const char *raw,size_t raw_n,
                             const char *key,char **updated,vr_error *error) {
    vr_json_document *new_request=NULL,*artifacts=NULL,*parsed_artifacts=NULL;
    char *encoded_artifacts=NULL,*new_artifacts=NULL;
    size_t encoded_n=0U,new_n=0U,updated_n=0U;
    vr_json_value field=report_field(request,vr_json_root_value(request),"artifacts");
    bool object=vr_json_root_is_object(request);
    bool okay=false;
    if (!vr_json_parse(object?raw:"{}",object?raw_n:2U,RESPONSE_MAX_BYTES,&new_request,error)) goto done;
    if (vr_json_value_is_object(request,field)) {
        if (!vr_json_value_write(request,field,RESPONSE_MAX_BYTES,&encoded_artifacts,&encoded_n,error) ||
            !vr_json_parse(encoded_artifacts,encoded_n,RESPONSE_MAX_BYTES,&artifacts,error)) goto done;
    } else if (!vr_json_parse("{}",2U,2U,&artifacts,error)) goto done;
    if (!vr_json_object_set_string(artifacts,"translation_context_key",key,strlen(key),error) ||
        !vr_json_write(artifacts,&new_artifacts,&new_n,error) ||
        !vr_json_parse(new_artifacts,new_n,RESPONSE_MAX_BYTES,&parsed_artifacts,error) ||
        !vr_json_object_copy_value(new_request,"artifacts",parsed_artifacts,vr_json_root_value(parsed_artifacts),error) ||
        !vr_json_write(new_request,updated,&updated_n,error) || updated_n>RESPONSE_MAX_BYTES) goto done;
    okay=true;
done:
    free(encoded_artifacts);free(new_artifacts);
    vr_json_document_free(new_request);vr_json_document_free(artifacts);vr_json_document_free(parsed_artifacts);
    return okay;
}
static bool context_write_response(const char *job_id,const char *key,report_text summary,
                                   const vr_json_document *memory,const vr_json_document *changed,
                                   const vr_json_document *affected,char **out,vr_error *error) {
    vr_json_document *doc=NULL;size_t n=0U;
    bool okay=vr_json_parse("{}",2U,2U,&doc,error) &&
        vr_json_object_set_bool(doc,"available",true,error) &&
        vr_json_object_set_string(doc,"job_id",job_id,strlen(job_id),error) &&
        vr_json_object_set_string(doc,"key",key,strlen(key),error) &&
        vr_json_object_set_string(doc,"summary",summary.s,summary.n,error) &&
        vr_json_object_copy_value(doc,"memory",memory,vr_json_root_value(memory),error) &&
        vr_json_object_copy_value(doc,"changed_terms",changed,vr_json_root_value(changed),error) &&
        vr_json_object_copy_value(doc,"affected_indices",affected,vr_json_root_value(affected),error) &&
        vr_json_write(doc,out,&n,error) && n<=RESPONSE_MAX_BYTES;
    vr_json_document_free(doc);
    return okay;
}

int vr_subtitle_translation_context_write(vr_db_pool *db,pthread_mutex_t *db_lane,
                                          const char *storage_root,const char *task_id,
                                          const char *body,size_t body_length,
                                          const atomic_bool *cancelled,
                                          char **response,vr_error *error) {
    if (response==NULL) return 500;
    *response=NULL;
    if (db==NULL || db_lane==NULL || task_id==NULL || storage_root==NULL || error==NULL)
        return report_error(response,500,"internal server error");
    unsigned char canonical_uuid[16];
    if (strlen(task_id)!=36U || !vr_agent_uuid_parse(task_id,36U,canonical_uuid))
        return report_error(response,400,"invalid UUID");
    vr_json_document *incoming=NULL,*request=NULL,*previous=NULL,*before=NULL,*memory=NULL,
        *changed=NULL,*segments=NULL,*affected=NULL;
    char *receipt=NULL,*before_json=NULL,*memory_json=NULL,*changed_json=NULL,*affected_json=NULL,
        *payload=NULL,*updated=NULL,*reply=NULL,*old_key=NULL;
    size_t receipt_n=0U,payload_n=0U,length=0U;
    const char *value,*detail="internal server error";
    char job_id[37]={0},key[128]={0};
    int status=500;
    bool lane=false,commit_attempted=false;
    vr_db_transaction *tx=NULL;vr_db_result *rows=NULL;vr_storage_new_file *installed=NULL;
    if (body==NULL || body_length>REPORT_MAX_BYTES || !report_depth_ok(body,body_length) ||
        !vr_json_parse(body,body_length,REPORT_MAX_BYTES,&incoming,error)) {
        status=400;detail="invalid input: translation context request JSON invalid";goto done;
    }
    if (!vr_json_root_is_object(incoming)) {
        status=400;detail="invalid input: translation context requires object";goto done;
    }
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    if (pthread_mutex_lock(db_lane)!=0) goto done;
    lane=true;
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    if (!vr_db_transaction_begin(db,&tx,error) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&rows,error)) goto done;
    vr_db_result_free(rows);rows=NULL;
    const char *params[]={task_id};
    /* Same latest legacy row and FOR UPDATE order as original, including
     * task existence only if no job. This lock fences competing writes. */
    if (!vr_db_transaction_query(tx,"SELECT id::text,CASE WHEN octet_length(request_json::text)<=4194304 "
        "THEN request_json::text END FROM subtitle_jobs WHERE task_id=$1::uuid "
        "ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE",1,params,&rows,error)) goto done;
    if (vr_db_result_rows(rows)==0U) {
        vr_db_result_free(rows);rows=NULL;
        if (!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)",1,params,&rows,error)) goto done;
        value=vr_db_result_value(rows,0U,0U,&length);
        if (value==NULL) goto done;
        status=404;detail=strcmp(value,"t")==0?"resource not found: subtitle job not found":"resource not found: task not found";
        goto done;
    }
    value=vr_db_result_value(rows,0U,0U,&length);
    if (value==NULL || length!=36U) goto done;
    memcpy(job_id,value,length);
    value=vr_db_result_value(rows,0U,1U,&receipt_n);
    if (value==NULL) {status=503;detail="subtitle report exceeds response budget";goto done;}
    receipt=strndup(value,receipt_n);
    vr_db_result_free(rows);rows=NULL;
    if (receipt==NULL || !report_depth_ok(receipt,receipt_n) ||
        !vr_json_parse(receipt,receipt_n,RESPONSE_MAX_BYTES,&request,error)) goto done;
    vr_json_value artifacts=report_field(request,vr_json_root_value(request),"artifacts");
    report_text prior_key=report_string(request,report_field(request,artifacts,"translation_context_key"));
    size_t begin,trimmed;
    if (!vr_management_trim_unicode_space(prior_key.s,prior_key.n,&begin,&trimmed)) goto done;
    if (trimmed!=0U) {
        if (!vr_storage_key_valid(prior_key.s+begin,trimmed)) {
            status=400;detail="invalid input: invalid storage key";goto done;
        }
        old_key=strndup(prior_key.s+begin,trimmed);
        if (old_key==NULL) goto done;
        int read_status=load_report_document(storage_root,old_key,cancelled,&previous,response,error);
        if (read_status!=200 && read_status!=404) {status=read_status;detail=NULL;goto done;}
        if (read_status==404) {free(*response);*response=NULL;}
    }
    if (!vr_subtitle_context_memory_normalize(previous,report_field(previous,vr_json_root_value(previous),"memory"),
                                             &before_json,error) ||
        !vr_subtitle_context_memory_normalize(incoming,report_field(incoming,vr_json_root_value(incoming),"memory"),
                                             &memory_json,error) ||
        !vr_json_parse(before_json,strlen(before_json),RESPONSE_MAX_BYTES,&before,error) ||
        !vr_json_parse(memory_json,strlen(memory_json),RESPONSE_MAX_BYTES,&memory,error)) goto done;
    if (context_empty(memory)) {
        status=400;detail="invalid input: translation context memory cannot be empty";goto done;
    }
    report_text summary=context_summary(incoming,previous);
    if (!vr_subtitle_context_changed_terms(before,memory,&changed_json,error) ||
        !vr_json_parse(changed_json,strlen(changed_json),RESPONSE_MAX_BYTES,&changed,error)) goto done;
    if (vr_json_value_size(changed,vr_json_root_value(changed))!=0U) {
        /* Same original READ COMMITTED asset lookup but use held connection
         * (rather than consume standalone's second pool slot). */
        if (!vr_db_transaction_query(tx,"SELECT storage_key FROM assets WHERE task_id=$1::uuid "
            "AND kind::text='segments_json' ORDER BY created_at DESC,id DESC LIMIT 1",1,params,&rows,error)) goto done;
        if (vr_db_result_rows(rows)!=0U) {
            value=vr_db_result_value(rows,0U,0U,&length);
            if (value!=NULL && vr_storage_key_valid(value,length)) {
                char *asset_key=strndup(value,length);
                vr_db_result_free(rows);rows=NULL;
                if (asset_key==NULL) goto done;
                int loaded=load_report_document(storage_root,asset_key,cancelled,&segments,response,error);
                free(asset_key);
                /* Original swallows any unreadable asset, never scans a substitute. */
                if (loaded!=200) {free(*response);*response=NULL;}
            }
        }
        vr_db_result_free(rows);rows=NULL;
    }
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    if (!vr_subtitle_context_affected_indices(changed,segments,&affected_json,error)) {
        if (error->code==VR_ERROR_UNAVAILABLE) {status=503;detail="context affected indices exceed work budget";}
        goto done;
    }
    if (!vr_json_parse(affected_json,strlen(affected_json),RESPONSE_MAX_BYTES,&affected,error) ||
        !new_context_key(task_id,key) || !context_payload(memory,summary,&payload,&payload_n,error) ||
        !context_pointer(request,receipt,receipt_n,key,&updated,error) ||
        !context_write_response(job_id,key,summary,memory,changed,affected,&reply,error)) goto done;
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    if (!vr_storage_install_new(storage_root,key,payload,payload_n,&installed,error)) {
        if (error->code==VR_ERROR_INVALID_ARGUMENT) {status=400;detail="invalid input: symbolic link in storage path";}
        goto done;
    }
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    const char *update_params[]={updated,job_id};
    unsigned long count=0UL;
    if (!vr_db_transaction_query(tx,"UPDATE subtitle_jobs SET request_json=$1::jsonb,updated_at=now() WHERE id=$2::uuid",
                                 2,update_params,&rows,error) ||
        !vr_db_result_affected_rows(rows,&count) || count!=1UL) goto done;
    vr_db_result_free(rows);rows=NULL;
    if (stopped(cancelled)) {status=503;detail="subtitle report interrupted";goto done;}
    /* COMMIT failure may mean the server committed but the reply was lost.
     * Keep the newly installed artifact on every attempted commit outcome;
     * deleting it could invalidate a durable pointer. */
    commit_attempted=true;
    bool committed=vr_db_transaction_commit(tx,error);tx=NULL;
    if (!committed) goto done;
    *response=reply;reply=NULL;status=200;
done:
    vr_db_result_free(rows);
    if (tx!=NULL) vr_db_transaction_rollback(tx);
    if (installed!=NULL) {
        vr_error ignored;
        (void)vr_storage_new_file_finish(installed,commit_attempted,&ignored);
    }
    if (lane) (void)pthread_mutex_unlock(db_lane);
    free(receipt);free(before_json);free(memory_json);free(changed_json);free(affected_json);
    free(payload);free(updated);free(reply);free(old_key);
    vr_json_document_free(incoming);vr_json_document_free(request);vr_json_document_free(previous);
    vr_json_document_free(before);vr_json_document_free(memory);vr_json_document_free(changed);
    vr_json_document_free(segments);vr_json_document_free(affected);
    return status==200 || (detail==NULL && *response!=NULL)?status:report_error(response,status,detail==NULL?"internal server error":detail);
}
