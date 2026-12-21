#include "subtitle_request.h"

#include "videoroll/crypto.h"
#include "videoroll/storage.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SNAPSHOT_LIMIT (8U * 1024U * 1024U)

static bool conflict(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_CONFLICT, "%s", message);
    return false;
}

bool vr_subtitle_asset_digest(vr_db_transaction *tx, const char *root,
                              const char *task, const char *kind, const char *key,
                              char digest[65], vr_error *error) {
    static const char sql[] =
        "SELECT sha256,size_bytes::text FROM assets WHERE task_id=$1::uuid"
        " AND kind::text=$2 AND storage_key=$3 ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *row = NULL;
    bool okay = false;
    uint64_t size;
    char bytes[32];
    if (!vr_db_transaction_query(tx, sql, 3, (const char *const[]){task, kind, key}, &row, error))
        return false;
    if (vr_db_result_rows(row) != 1U) {
        conflict(error, "resume asset ownership missing");
        goto done;
    }
    if (!vr_storage_file_sha256(root, key, digest, &size, error)) {
        if (error->code == VR_ERROR_NOT_FOUND || strcmp(error->message, "storage file is not regular") == 0)
            conflict(error, "resume asset missing");
        goto done;
    }
    (void)snprintf(bytes, sizeof(bytes), "%" PRIu64, size);
    const char *saved_digest = vr_db_result_value(row, 0U, 0U, NULL);
    const char *saved_size = vr_db_result_value(row, 0U, 1U, NULL);
    if (size == 0U || saved_digest == NULL || strcmp(saved_digest, digest) != 0 ||
        saved_size == NULL || strcmp(saved_size, bytes) != 0) {
        conflict(error, "resume asset differs from original recorded digest or size");
        goto done;
    }
    okay = true;
done:
    vr_db_result_free(row);
    return okay;
}

static bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool validate_cues(const vr_json_document *doc, vr_error *error) {
    size_t count;
    if (!vr_json_array_size(doc, &count) || count == 0U || count > 100000U)
        return conflict(error, "legacy snapshot cue count invalid");
    vr_json_value cues = vr_json_root_value(doc);
    uint64_t previous = 0U;
    for (size_t i = 0U; i < count; ++i) {
        vr_json_value cue = vr_json_array_get_value(doc, cues, i);
        double start, end;
        if (!vr_json_value_number(doc, vr_json_object_get_value(doc, cue, "start"), &start) ||
            !vr_json_value_number(doc, vr_json_object_get_value(doc, cue, "end"), &end) ||
            !(start >= 0.0 && start <= 172800.0 && end >= 0.0 && end <= 172800.0))
            return conflict(error, "invalid legacy cue time");
        uint64_t start_ms = (uint64_t)(start * 1000.0 + 0.5);
        uint64_t end_ms = (uint64_t)(end * 1000.0 + 0.5);
        const char *text, *secondary;
        size_t primary_length, secondary_length;
        if (!vr_json_value_is_string(doc, vr_json_object_get_value(doc, cue, "text"), &text, &primary_length) ||
            !vr_subtitle_nonblank(text, primary_length)) return conflict(error, "empty legacy subtitle cue");
        if (vr_json_value_is_string(doc, vr_json_object_get_value(doc, cue, "secondary_text"),
                                    &secondary, &secondary_length) && secondary_length > 20000U &&
            vr_subtitle_nonblank(secondary, secondary_length))
            return conflict(error, "legacy secondary cue too long");
        if (start_ms >= end_ms) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid timing for cue %zu", i);
            return false;
        }
        if (primary_length > 20000U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cue %zu too long", i);
            return false;
        }
        if (start_ms < previous) return conflict(error, "legacy subtitle timeline is not ordered");
        previous = start_ms;
    }
    return true;
}

static bool snapshot(const char *root, const char *task, const char *key,
                     const char *role, char digest[65], vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    char prefix[80];
    char *bytes = NULL;
    size_t size;
    unsigned char hash[32];
    vr_json_document *doc = NULL;
    bool okay = false;
    (void)snprintf(prefix, sizeof(prefix), "sub/%s/%s_", task, role);
    size_t prefix_length = strlen(prefix);
    if (strncmp(key, prefix, prefix_length) != 0 || strlen(key) != prefix_length + 34U ||
        strcmp(key + prefix_length + 29U, ".json") != 0)
        return conflict(error, "legacy snapshot is not in the original task namespace");
    const char *name = key + prefix_length;
    if (name[16] != '_') return conflict(error, "legacy snapshot name missing content digest");
    for (size_t i = 0U; i < 29U; ++i) {
        if (i != 16U && !is_hex(name[i])) return conflict(error, "invalid original snapshot name");
    }
    if (!vr_storage_read_file(root, key, SNAPSHOT_LIMIT, &bytes, &size, error)) {
        if (error->code == VR_ERROR_NOT_FOUND) return conflict(error, "legacy snapshot missing");
        if (strcmp(error->message, "storage file exceeds the read budget") == 0 ||
            strcmp(error->message, "storage file is not regular") == 0)
            return conflict(error, "legacy snapshot empty or oversized");
        return false;
    }
    if (size == 0U) {
        conflict(error, "legacy snapshot empty or oversized");
        goto done;
    }
    if (!vr_crypto_sha256((const unsigned char *)bytes, size, hash)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to hash subtitle snapshot");
        goto done;
    }
    for (size_t i = 0U; i < sizeof(hash); ++i) {
        digest[2U * i] = hex[hash[i] >> 4U];
        digest[2U * i + 1U] = hex[hash[i] & 15U];
    }
    digest[64] = '\0';
    if (memcmp(digest, name, 16U) != 0) {
        conflict(error, "legacy snapshot content digest mismatch");
        goto done;
    }
    if (!vr_json_parse(bytes, size, SNAPSHOT_LIMIT, &doc, error)) {
        conflict(error, "invalid legacy subtitle JSON");
        goto done;
    }
    okay = validate_cues(doc, error);
done:
    vr_json_document_free(doc);
    free(bytes);
    return okay;
}

bool vr_subtitle_resume_prepare(vr_db_transaction *tx, const char *root,
                                const vr_subtitle_request *request, char **plan, vr_error *error) {
    static const char original_sql[] =
        "SELECT id::text,CASE WHEN jsonb_typeof(request_json#>'{artifacts,source_segments_key}')='string'"
        " THEN request_json#>>'{artifacts,source_segments_key}' END,"
        " CASE WHEN jsonb_typeof(request_json#>'{artifacts,final_subtitle_segments_key}')='string'"
        " THEN NULLIF(request_json#>>'{artifacts,final_subtitle_segments_key}','') END,"
        " COALESCE(request_json#>'{translate,enabled}'='true'::jsonb,false)::text"
        " FROM subtitle_jobs WHERE task_id=$1::uuid AND status::text IN ('failed','succeeded')"
        " AND request_json#>>'{input,key}'=$2"
        " AND NULLIF(request_json#>>'{artifacts,source_segments_key}','') IS NOT NULL"
        " AND ($3::text IS NULL OR request_json#>>'{artifacts,source_segments_key}'=$3)"
        " AND ($4::text IS NULL OR request_json#>>'{artifacts,final_subtitle_segments_key}'=$4)"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char plan_sql[] =
        "SELECT jsonb_build_object('original_job',$1::uuid,"
        " 'video',jsonb_build_object('key',$2::text,'sha256',$3::text),"
        " 'source',jsonb_build_object('key',$4::text,'sha256',$5::text),"
        " 'final_segments',CASE WHEN $6::text IS NOT NULL THEN"
        " jsonb_build_object('key',$6::text,'sha256',$7::text) END,"
        " 'original_translated',$8::boolean)::text";
    vr_db_result *original = NULL, *result = NULL;
    char video_sha[65], source_sha[65], actual[65], final_sha[65];
    bool okay = false;
    *plan = NULL;
    if (!request->resume) return true;
    if (!vr_db_transaction_query(tx, original_sql, 4, (const char *const[]){request->task_id,
            request->raw_key, request->source_key, request->final_key}, &original, error)) goto done;
    bool implicit = request->source_key == NULL && request->final_key == NULL;
    if (vr_db_result_rows(original) == 0U) {
        okay = implicit || conflict(error, "no original subtitle request proves the selected artifacts and raw video");
        goto done;
    }
    const char *source = vr_db_result_value(original, 0U, 1U, NULL);
    const char *final = implicit ? vr_db_result_value(original, 0U, 2U, NULL) : request->final_key;
    if (source == NULL) {
        conflict(error, "source artifact missing");
        goto done;
    }
    if (!vr_subtitle_asset_digest(tx, root, request->task_id, "video_raw", request->raw_key, video_sha, error) ||
        !vr_subtitle_asset_digest(tx, root, request->task_id, "segments_json", source, source_sha, error) ||
        !snapshot(root, request->task_id, source, "segments", actual, error)) goto done;
    if (strcmp(source_sha, actual) != 0) {
        conflict(error, "source snapshot changed");
        goto done;
    }
    if (final != NULL && !snapshot(root, request->task_id, final, "subtitle_segments", final_sha, error))
        goto done;
    if (!vr_db_transaction_query(tx, plan_sql, 8, (const char *const[]){
            vr_db_result_value(original, 0U, 0U, NULL), request->raw_key, video_sha, source,
            source_sha, final, final != NULL ? final_sha : NULL,
            vr_db_result_value(original, 0U, 3U, NULL)}, &result, error)) goto done;
    size_t length;
    const char *json = vr_db_result_value(result, 0U, 0U, &length);
    if (json == NULL || (*plan = malloc(length + 1U)) == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize subtitle resume plan");
        goto done;
    }
    memcpy(*plan, json, length + 1U);
    okay = true;
done:
    vr_db_result_free(original);
    vr_db_result_free(result);
    return okay;
}
