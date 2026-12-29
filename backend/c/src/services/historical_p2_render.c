#define _POSIX_C_SOURCE 200809L

#include "videoroll/historical_p2_render.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VR_HISTORICAL_P2_ENGINE "rust-historical-p2-render"
#define VR_HISTORICAL_P2_LEASE_SECONDS 180
#define VR_HISTORICAL_P2_JSON_LIMIT (4U * 1024U * 1024U)

static void historical_conflict(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_CONFLICT, "%s", message);
}

static bool copy_cell(const vr_db_result *result, size_t row, size_t column,
                      char *output, size_t capacity, bool nullable,
                      bool *is_null, vr_error *error) {
    const char *value;
    size_t length = 0U;
    if (result == NULL || output == NULL || capacity == 0U ||
        row >= vr_db_result_rows(result) || column >= vr_db_result_columns(result)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "historical P2 query result is incomplete");
        return false;
    }
    if (vr_db_result_is_null(result, row, column)) {
        if (!nullable) {
            vr_error_set(error, VR_ERROR_INTERNAL, "historical P2 query returned an unexpected null");
            return false;
        }
        output[0] = '\0';
        if (is_null != NULL) *is_null = true;
        return true;
    }
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length >= capacity || memchr(value, '\0', length) != NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "historical P2 query value exceeds its limit");
        return false;
    }
    memcpy(output, value, length);
    output[length] = '\0';
    if (is_null != NULL) *is_null = false;
    return true;
}

static char *copy_cell_alloc(const vr_db_result *result, size_t row, size_t column,
                             vr_error *error) {
    size_t length = 0U;
    const char *value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length > VR_HISTORICAL_P2_JSON_LIMIT ||
        memchr(value, '\0', length) != NULL) {
        historical_conflict(error, "historical P2 JSON exceeds its limit");
        return NULL;
    }
    char *copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy historical P2 JSON");
        return NULL;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    return copy;
}

static bool query(vr_db_transaction *transaction, const char *sql, int count,
                  const char *const parameters[], vr_db_result **result,
                  vr_error *error) {
    *result = NULL;
    return vr_db_transaction_query(transaction, sql, count, parameters, result, error);
}

static bool command_one(vr_db_transaction *transaction, const char *sql, int count,
                        const char *const parameters[], vr_error *error) {
    vr_db_result *result = NULL;
    unsigned long affected = 0UL;
    bool okay = query(transaction, sql, count, parameters, &result, error) &&
        vr_db_result_affected_rows(result, &affected) && affected == 1UL;
    if (!okay && (error == NULL || error->code == VR_ERROR_NONE)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "historical P2 state changed during recovery");
    }
    vr_db_result_free(result);
    return okay;
}

static bool canonical_uuid(const char *input, size_t length, char output[37]) {
    if (input == NULL || length != 36U || output == NULL) return false;
    for (size_t i = 0U; i < length; ++i) {
        unsigned char byte = (unsigned char)input[i];
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (byte != '-') return false;
            output[i] = '-';
        } else if (isxdigit(byte)) {
            output[i] = (char)tolower(byte);
        } else {
            return false;
        }
    }
    output[36] = '\0';
    return true;
}

static bool string_value(const vr_json_document *document, vr_json_value value,
                         const char **text, size_t *length) {
    return vr_json_value_is_string(document, value, text, length) &&
        memchr(*text, '\0', *length) == NULL;
}

static bool profile_document(const vr_json_document *request,
                             vr_json_document **profile,
                             char **profile_json, size_t *profile_length,
                             vr_error *error) {
    static const char defaults[] =
        "{\"burn_in\":true,\"soft_sub\":false,\"video_codec\":\"h264\","
        "\"use_intel_gpu\":false,\"video_crf\":null,\"video_preset\":null,"
        "\"rate_control\":null,\"bitrate_kbps\":null,\"ass_style\":\"clean_white\"}";
    static const char *const bool_fields[] = {"burn_in", "soft_sub", "use_intel_gpu"};
    static const char *const string_fields[] = {"video_codec", "video_preset", "rate_control", "ass_style"};
    static const char *const number_fields[] = {"video_crf", "bitrate_kbps"};
    vr_json_document *document = NULL;
    vr_json_value request_root = vr_json_root_value(request);
    vr_json_value source = vr_json_object_get_value(request, request_root, "render");
    const char *codec;
    const char *style;
    size_t codec_length;
    size_t style_length;
    uint64_t number;
    bool boolean;
    if (source != NULL && !vr_json_value_is_object(request, source)) {
        historical_conflict(error, "invalid historical render profile");
        return false;
    }
    if (!vr_json_parse(defaults, sizeof(defaults) - 1U, 4096U, &document, error)) return false;
    for (size_t i = 0U; i < sizeof(bool_fields) / sizeof(bool_fields[0]); ++i) {
        vr_json_value value = vr_json_object_get_value(request, source, bool_fields[i]);
        if (value != NULL && (!vr_json_value_is_bool(request, value, &boolean) ||
            !vr_json_object_copy_value(document, bool_fields[i], request, value, error))) {
            historical_conflict(error, "invalid historical render profile");
            vr_json_document_free(document);
            return false;
        }
    }
    for (size_t i = 0U; i < sizeof(string_fields) / sizeof(string_fields[0]); ++i) {
        vr_json_value value = vr_json_object_get_value(request, source, string_fields[i]);
        if (value != NULL && !vr_json_value_is_null(request, value) &&
            (!string_value(request, value, &codec, &codec_length) ||
             !vr_json_object_copy_value(document, string_fields[i], request, value, error))) {
            historical_conflict(error, "invalid historical render profile");
            vr_json_document_free(document);
            return false;
        }
        if (value != NULL && vr_json_value_is_null(request, value) &&
            strcmp(string_fields[i], "video_preset") != 0 &&
            strcmp(string_fields[i], "rate_control") != 0) {
            historical_conflict(error, "invalid historical render profile");
            vr_json_document_free(document);
            return false;
        }
        if (value != NULL && vr_json_value_is_null(request, value) &&
            !vr_json_object_copy_value(document, string_fields[i], request, value, error)) {
            vr_json_document_free(document);
            return false;
        }
    }
    for (size_t i = 0U; i < sizeof(number_fields) / sizeof(number_fields[0]); ++i) {
        vr_json_value value = vr_json_object_get_value(request, source, number_fields[i]);
        uint64_t maximum = strcmp(number_fields[i], "video_crf") == 0 ? UINT8_MAX : UINT32_MAX;
        if (value != NULL && !vr_json_value_is_null(request, value) &&
            (!vr_json_value_u64(request, value, &number) || number > maximum)) {
            historical_conflict(error, "invalid historical render profile");
            vr_json_document_free(document);
            return false;
        }
        if (value != NULL && !vr_json_object_copy_value(document, number_fields[i], request, value, error)) {
            vr_json_document_free(document);
            return false;
        }
    }
    if (!vr_json_object_string(document, "video_codec", &codec, &codec_length) ||
        !vr_json_object_string(document, "ass_style", &style, &style_length) ||
        !((codec_length == 4U && memcmp(codec, "h264", 4U) == 0) ||
          (codec_length == 3U && memcmp(codec, "avc", 3U) == 0) ||
          (codec_length == 4U && memcmp(codec, "hevc", 4U) == 0) ||
          (codec_length == 4U && memcmp(codec, "h265", 4U) == 0) ||
          (codec_length == 3U && memcmp(codec, "av1", 3U) == 0)) ||
        style_length != sizeof("clean_white") - 1U ||
        memcmp(style, "clean_white", style_length) != 0 ||
        !vr_json_write(document, profile_json, profile_length, error)) {
        historical_conflict(error, "historical P2 profile requires unsupported ASS or encoder options");
        vr_json_document_free(document);
        return false;
    }
    *profile = document;
    return true;
}

static bool get_asset_digest(vr_db_transaction *transaction, const char *task_id,
                             const char *kind, const char *key,
                             char sha[65], char size[32], vr_error *error) {
    static const char sql[] =
        "SELECT sha256,size_bytes::text FROM assets WHERE task_id=$1::uuid"
        " AND storage_key=$2 AND kind::text=$3 ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *result = NULL;
    const char *parameters[] = {task_id, key, kind};
    size_t sha_length = 0U;
    bool ignored_null = false;
    bool okay = false;
    if (!query(transaction, sql, 3, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U) ||
        vr_db_result_is_null(result, 0U, 1U)) {
        historical_conflict(error, "historical P2 source asset missing");
        goto done;
    }
    const char *sha_value = vr_db_result_value(result, 0U, 0U, &sha_length);
    if (sha_value == NULL || sha_length != 64U) {
        historical_conflict(error, "historical P2 asset lacks checksum or size");
        goto done;
    }
    for (size_t i = 0U; i < sha_length; ++i) {
        if (!isxdigit((unsigned char)sha_value[i])) {
            historical_conflict(error, "historical P2 asset lacks checksum or size");
            goto done;
        }
    }
    if (!copy_cell(result, 0U, 0U, sha, 65U, false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, size, 32U, false, &ignored_null, error)) goto done;
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(size, &end, 10);
    if (errno != 0 || end == size || *end != '\0' || parsed == 0ULL || parsed > INT64_MAX) {
        historical_conflict(error, "historical P2 asset lacks checksum or size");
        goto done;
    }
    okay = true;
done:
    vr_db_result_free(result);
    return okay;
}

static bool build_evidence(vr_db_transaction *transaction, const char *task_id,
                           const char *render_id, const char *dubbing_id,
                           const vr_json_document *request,
                           const vr_json_document *output,
                           char **evidence_json, size_t *evidence_length,
                           vr_error *error) {
    static const char make_evidence[] =
        "SELECT jsonb_build_object('render_id',$1::uuid,'dubbing_id',$2::uuid,"
        "'files',jsonb_build_array(jsonb_build_object('key',$3::text,'sha256',$4::text,'size',$5::bigint),"
        "jsonb_build_object('key',$6::text,'sha256',$7::text,'size',$8::bigint),"
        "jsonb_build_object('key',$9::text,'sha256',$10::text)),'profile',$11::jsonb)::text";
    vr_json_document *profile = NULL;
    char *profile_text = NULL;
    size_t profile_length = 0U;
    const char *video_key;
    const char *audio_key;
    const char *srt_key;
    const char *source_video;
    const char *output_audio;
    const char *aligned_srt;
    size_t video_length, audio_length, srt_length, source_length, output_audio_length, aligned_srt_length;
    char output_render[37];
    char output_dub[37];
    char video_sha[65], video_size[32], audio_sha[65], audio_size[32];
    char srt_hash[65];
    char expected_prefix[80];
    size_t expected_prefix_length;
    vr_json_value request_root = vr_json_root_value(request);
    vr_json_value output_root = vr_json_root_value(output);
    vr_json_value youdub = vr_json_object_get_value(output, output_root, "youdub");
    const char *stage;
    size_t stage_length;
    bool flag;
    vr_db_result *result = NULL;
    bool okay = false;
    if (!vr_json_root_is_object(request) || !vr_json_root_is_object(output) ||
        !canonical_uuid(render_id, strlen(render_id), output_render) ||
        !canonical_uuid(dubbing_id, strlen(dubbing_id), output_dub)) {
        historical_conflict(error, "incomplete historical P2 handoff");
        goto done;
    }
    vr_json_value old_video = vr_json_object_get_value(output, output_root, "video_key");
    if (old_video != NULL && !vr_json_value_is_null(output, old_video) &&
        (!string_value(output, old_video, &source_video, &source_length) || source_length != 0U)) {
        historical_conflict(error, "historical P2 handoff identity mismatch");
        goto done;
    }
    vr_json_value dubbing_value = vr_json_object_get_value(request, request_root, "dubbing_job_id");
    vr_json_value render_value = vr_json_object_get_value(output, output_root, "render_job_id");
    vr_json_value output_dub_value = vr_json_object_get_value(output, youdub, "task_id");
    vr_json_value stage_value = vr_json_object_get_value(output, youdub, "stage");
    if (!string_value(request, dubbing_value, &source_video, &source_length) ||
        !canonical_uuid(source_video, source_length, output_dub) ||
        strcmp(output_dub, dubbing_id) != 0 ||
        !string_value(output, render_value, &source_video, &source_length) ||
        !canonical_uuid(source_video, source_length, output_render) ||
        strcmp(output_render, render_id) != 0 ||
        !string_value(output, output_dub_value, &source_video, &source_length) ||
        !canonical_uuid(source_video, source_length, output_dub) ||
        strcmp(output_dub, dubbing_id) != 0 ||
        !string_value(output, stage_value, &stage, &stage_length) ||
        stage_length != sizeof("rendering_p2") - 1U ||
        memcmp(stage, "rendering_p2", stage_length) != 0) {
        historical_conflict(error, "historical P2 handoff identity mismatch");
        goto done;
    }
    vr_json_value burn_in = vr_json_object_get_value(request, request_root, "burn_in");
    vr_json_value runtime_profile = vr_json_object_get_value(request, request_root, "runtime_profile");
    if (!vr_json_value_is_bool(request, burn_in, &flag) || !flag ||
        !vr_json_value_is_bool(request, runtime_profile, &flag) || flag) {
        historical_conflict(error, "historical P2 media association mismatch");
        goto done;
    }
    vr_json_value ass_key = vr_json_object_get_value(request, request_root, "ass_key");
    if (ass_key != NULL && !vr_json_value_is_null(request, ass_key) &&
        (!string_value(request, ass_key, &source_video, &source_length) || source_length != 0U)) {
        historical_conflict(error, "historical P2 profile requires unsupported ASS or encoder options");
        goto done;
    }
    vr_json_value render_profile = vr_json_object_get_value(request, request_root, "render");
    const char *const scale_fields[] = {"primary_font_scale_percent", "secondary_font_scale_percent"};
    for (size_t i = 0U; i < sizeof(scale_fields) / sizeof(scale_fields[0]); ++i) {
        vr_json_value scale = vr_json_object_get_value(request, render_profile, scale_fields[i]);
        int64_t parsed_scale;
        if (scale != NULL && (!vr_json_value_i64(request, scale, &parsed_scale) || parsed_scale != 100)) {
            historical_conflict(error, "custom subtitle scaling requires manual recovery");
            goto done;
        }
    }
    if (!string_value(request, vr_json_object_get_value(request, request_root, "input_key"),
                      &video_key, &video_length) ||
        !string_value(request, vr_json_object_get_value(request, request_root, "audio_key"),
                      &audio_key, &audio_length) ||
        !string_value(request, vr_json_object_get_value(request, request_root, "srt_key"),
                      &srt_key, &srt_length) ||
        !vr_storage_key_valid(video_key, video_length) ||
        !vr_storage_key_valid(audio_key, audio_length) ||
        !vr_storage_key_valid(srt_key, srt_length)) {
        historical_conflict(error, "historical P2 media association mismatch");
        goto done;
    }
    if (!string_value(output, vr_json_object_get_value(output, output_root, "source_video_key"),
                      &source_video, &source_length) || source_length != video_length ||
        memcmp(source_video, video_key, video_length) != 0 ||
        !string_value(output, vr_json_object_get_value(output, output_root, "audio_key"),
                      &output_audio, &output_audio_length) || output_audio_length != audio_length ||
        memcmp(output_audio, audio_key, audio_length) != 0 ||
        !string_value(output, vr_json_object_get_value(output, output_root, "aligned_srt_key"),
                      &aligned_srt, &aligned_srt_length) || aligned_srt_length != srt_length ||
        memcmp(aligned_srt, srt_key, srt_length) != 0) {
        historical_conflict(error, "historical P2 media association mismatch");
        goto done;
    }
    int prefix_length = snprintf(expected_prefix, sizeof(expected_prefix), "sub/%s/dubbed-", task_id);
    if (prefix_length < 0 || (size_t)prefix_length >= sizeof(expected_prefix)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format historical P2 subtitle identity");
        goto done;
    }
    expected_prefix_length = (size_t)prefix_length;
    if (srt_length != expected_prefix_length + 64U + sizeof(".srt") - 1U ||
        memcmp(srt_key, expected_prefix, expected_prefix_length) != 0 ||
        memcmp(srt_key + expected_prefix_length + 64U, ".srt", sizeof(".srt") - 1U) != 0) {
        historical_conflict(error, "aligned SRT lacks historical content identity");
        goto done;
    }
    memcpy(srt_hash, srt_key + expected_prefix_length, 64U);
    srt_hash[64] = '\0';
    for (size_t i = 0U; i < 64U; ++i) {
        if (!isxdigit((unsigned char)srt_hash[i])) {
            historical_conflict(error, "aligned SRT lacks historical content identity");
            goto done;
        }
    }
    if (!get_asset_digest(transaction, task_id, "video_raw", video_key,
                          video_sha, video_size, error) ||
        !get_asset_digest(transaction, task_id, "dubbing_audio", audio_key,
                          audio_sha, audio_size, error) ||
        !profile_document(request, &profile, &profile_text, &profile_length, error)) goto done;
    const char *parameters[] = {render_id, dubbing_id, video_key, video_sha,
        video_size, audio_key, audio_sha, audio_size, srt_key, srt_hash, profile_text};
    if (!query(transaction, make_evidence, 11, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U) goto done;
    *evidence_json = copy_cell_alloc(result, 0U, 0U, error);
    if (*evidence_json == NULL) goto done;
    *evidence_length = strlen(*evidence_json);
    okay = true;
done:
    vr_db_result_free(result);
    vr_json_document_free(profile);
    free(profile_text);
    return okay;
}

bool vr_historical_p2_enqueue(vr_db_pool *database, const char *execution_id,
                              const char *reason, vr_error *error) {
    static const char find_execution[] =
        "SELECT e.render_job_id::text,j.task_id::text FROM render_executions e"
        " JOIN render_jobs j ON j.id=e.render_job_id"
        " WHERE e.id=$1::uuid AND e.runtime_engine='python'";
    static const char task_lock[] =
        "SELECT runtime_owner,status::text FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char task_blocked[] =
        "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state"
        " NOT IN ('succeeded','failed','canceled','completed','launch_failed')) OR"
        " EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid"
        " AND state::text IN ('draft','submitting','unknown'))";
    static const char render_lock[] =
        "SELECT status::text,request_json::text,lease_owner,(lease_until IS NOT NULL)::text,"
        "COALESCE(operation_key,'') FROM render_jobs WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char dubbing_lock[] =
        "SELECT status,output_json::text,lease_owner,(lease_until IS NOT NULL)::text"
        " FROM dubbing_jobs WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char execution_lock[] =
        "SELECT state,COALESCE(lease_until>now(),false)::text,"
        "COALESCE((output_json->'output_asset_id' IS NOT NULL AND output_json->'output_asset_id'<>'null'::jsonb),false)::text"
        " FROM render_executions WHERE id=$1::uuid AND render_job_id=$2::uuid"
        " AND runtime_engine='python' FOR UPDATE";
    static const char old_operation[] =
        "SELECT runtime_engine,task_id::text,status,request_json::text"
        " FROM operation_inbox WHERE operation_key=$1 FOR UPDATE";
    static const char blocked_work[] =
        "SELECT EXISTS(SELECT 1 FROM render_executions WHERE render_job_id=$1::uuid"
        " AND (state NOT IN ('failed','canceled','lost') OR lease_until>now())) OR"
        " EXISTS(SELECT 1 FROM assets WHERE task_id=$2::uuid AND kind::text='video_dubbed') OR"
        " EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$2::uuid"
        " AND runtime_engine<>'rust-task-cutover' AND status NOT IN ('completed','succeeded','failed','canceled')) OR"
        " EXISTS(SELECT 1 FROM outbox_events x WHERE x.aggregate_id IN ($1::text,$3::text)"
        " AND NOT (x.status IN ('native_completed','dispatched') AND EXISTS(SELECT 1 FROM operation_inbox i"
        " WHERE i.operation_key=x.operation_key AND i.status='completed'))) OR"
        " EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=$2::uuid AND j.id<>$1::uuid"
        " AND j.status::text IN ('queued','running')) OR"
        " EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=$2::uuid AND d.id<>$3::uuid"
        " AND d.status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested'))";
    static const char insert_operation[] =
        "INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,max_attempts)"
        " VALUES(gen_random_uuid(),$1,$2,$3::uuid,'pending',$4::jsonb ||"
        " jsonb_build_object('execution_id',$5::uuid,'reason',$6::text),1)";
    static const char render_update[] =
        "UPDATE render_jobs SET status='queued',progress=0,retry_count=retry_count+1,"
        " started_at=NULL,finished_at=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid";
    static const char dubbing_update[] =
        "UPDATE dubbing_jobs SET status='rendering',error_message=NULL,updated_at=now() WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[6];
    char render_id[37], task_id[37], dubbing_id[37], operation_key[96];
    char task_owner[64], task_status[48];
    char render_status[48];
    char *render_request = NULL;
    char render_operation_key[256];
    char dubbing_status[48];
    char *dubbing_output = NULL;
    char execution_state[48], execution_lease[16], has_output_asset[16];
    bool ignored_null = false;
    bool execution_lease_live = false;
    bool blocked = false;
    bool okay = false;
    vr_json_document *request = NULL;
    vr_json_document *output = NULL;
    char *evidence = NULL;
    size_t evidence_length = 0U;
    if (database == NULL || execution_id == NULL || reason == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "historical P2 requeue arguments are required");
        return false;
    }
    vr_error_clear(error);
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    parameters[0] = execution_id;
    if (!query(transaction, find_execution, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, render_id, sizeof(render_id), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, task_id, sizeof(task_id), false, &ignored_null, error)) {
        if (vr_db_result_rows(result) == 0U) historical_conflict(error, "not a historical P2 execution");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = task_id;
    if (!query(transaction, task_lock, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, task_owner, sizeof(task_owner), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, task_status, sizeof(task_status), false, &ignored_null, error)) {
        historical_conflict(error, "historical P2 requires a Rust-owned, non-stopped task");
        goto done;
    }
    if (strcmp(task_owner, "rust") != 0 || strcmp(task_status, "canceled") == 0 ||
        strcmp(task_status, "publishing") == 0) {
        historical_conflict(error, "historical P2 requires a Rust-owned, non-stopped task");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!query(transaction, task_blocked, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, render_status, sizeof(render_status), false, &ignored_null, error)) goto done;
    blocked = strcmp(render_status, "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (blocked) {
        historical_conflict(error, "active or uncertain workflow/publication blocks historical P2 recovery");
        goto done;
    }
    parameters[0] = render_id;
    parameters[1] = task_id;
    if (!query(transaction, render_lock, 2, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, render_status, sizeof(render_status), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 4U, render_operation_key, sizeof(render_operation_key), true, &ignored_null, error)) {
        historical_conflict(error, "historical P2 render job not found");
        goto done;
    }
    render_request = copy_cell_alloc(result, 0U, 1U, error);
    if (render_request == NULL) goto done;
    bool render_has_lease = !vr_db_result_is_null(result, 0U, 2U) ||
        strcmp(vr_db_result_value(result, 0U, 3U, NULL), "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_json_parse(render_request, strlen(render_request), VR_HISTORICAL_P2_JSON_LIMIT,
                       &request, error) || !vr_json_root_is_object(request)) {
        historical_conflict(error, "incomplete historical P2 handoff");
        goto done;
    }
    const char *dub_text = NULL;
    size_t dub_length = 0U;
    if (!vr_json_object_string(request, "dubbing_job_id", &dub_text, &dub_length) ||
        !canonical_uuid(dub_text, dub_length, dubbing_id)) {
        historical_conflict(error, "invalid historical P2 identity");
        goto done;
    }
    int key_length = snprintf(operation_key, sizeof(operation_key), "rust-historical-p2-render:%s", render_id);
    if (key_length < 0 || (size_t)key_length >= sizeof(operation_key)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format historical P2 operation key");
        goto done;
    }
    parameters[0] = dubbing_id;
    parameters[1] = task_id;
    if (!query(transaction, dubbing_lock, 2, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, dubbing_status, sizeof(dubbing_status), false, &ignored_null, error)) {
        historical_conflict(error, "historical dubbing job not found");
        goto done;
    }
    dubbing_output = copy_cell_alloc(result, 0U, 1U, error);
    if (dubbing_output == NULL) goto done;
    bool dubbing_has_lease = !vr_db_result_is_null(result, 0U, 2U) ||
        strcmp(vr_db_result_value(result, 0U, 3U, NULL), "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = execution_id;
    parameters[1] = render_id;
    if (!query(transaction, execution_lock, 2, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, execution_state, sizeof(execution_state), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, execution_lease, sizeof(execution_lease), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 2U, has_output_asset, sizeof(has_output_asset), false, &ignored_null, error)) {
        historical_conflict(error, "not a historical P2 execution");
        goto done;
    }
    execution_lease_live = strcmp(execution_lease, "t") == 0 ||
        strcmp(execution_lease, "true") == 0;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = operation_key;
    if (!query(transaction, old_operation, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        char engine[64], old_task[37], old_status[48], old_request[4096], old_execution[37];
        if (!copy_cell(result, 0U, 0U, engine, sizeof(engine), false, &ignored_null, error) ||
            !copy_cell(result, 0U, 1U, old_task, sizeof(old_task), true, &ignored_null, error) ||
            !copy_cell(result, 0U, 2U, old_status, sizeof(old_status), false, &ignored_null, error) ||
            !copy_cell(result, 0U, 3U, old_request, sizeof(old_request), false, &ignored_null, error)) goto done;
        vr_json_document *old_doc = NULL;
        const char *old_id_text = NULL;
        size_t old_id_length = 0U;
        bool identity_ok = vr_json_parse(old_request, strlen(old_request), 4096U, &old_doc, error) &&
            vr_json_object_string(old_doc, "execution_id", &old_id_text, &old_id_length) &&
            canonical_uuid(old_id_text, old_id_length, old_execution);
        vr_json_document_free(old_doc);
        if (strcmp(engine, VR_HISTORICAL_P2_ENGINE) != 0 || strcmp(old_task, task_id) != 0 ||
            !identity_ok || strcmp(old_execution, execution_id) != 0) {
            historical_conflict(error, "historical P2 recovery operation collision");
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
        if (strcmp(old_status, "pending") == 0 || strcmp(old_status, "running") == 0 ||
            strcmp(old_status, "completed") == 0) {
            okay = vr_db_transaction_commit(transaction, error);
            transaction = NULL;
            goto done;
        }
        historical_conflict(error, "prior historical P2 recovery failed; inspect its receipt before another attempt");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if ((strcmp(render_status, "failed") != 0 && strcmp(render_status, "canceled") != 0) ||
        (strcmp(dubbing_status, "failed") != 0 && strcmp(dubbing_status, "paused") != 0) ||
        (strcmp(execution_state, "failed") != 0 && strcmp(execution_state, "canceled") != 0 &&
         strcmp(execution_state, "lost") != 0) || execution_lease_live ||
        strcmp(has_output_asset, "t") == 0 ||
        render_has_lease || dubbing_has_lease ||
        strcmp(render_operation_key, "") == 0) {
        historical_conflict(error, "historical P2 execution is not safely retryable");
        goto done;
    }
    char expected_key[96];
    int expected_key_length = snprintf(expected_key, sizeof(expected_key), "youdub:p2-render:%s", dubbing_id);
    if (expected_key_length < 0 || (size_t)expected_key_length >= sizeof(expected_key) ||
        strcmp(render_operation_key, expected_key) != 0) {
        historical_conflict(error, "historical P2 render operation key mismatch");
        goto done;
    }
    parameters[0] = render_id;
    parameters[1] = task_id;
    parameters[2] = dubbing_id;
    if (!query(transaction, blocked_work, 3, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, render_status, sizeof(render_status), false, &ignored_null, error)) goto done;
    blocked = strcmp(render_status, "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (blocked) {
        historical_conflict(error, "historical P2 has other execution, output or unsettled work");
        goto done;
    }
    if (!vr_json_parse(dubbing_output, strlen(dubbing_output), VR_HISTORICAL_P2_JSON_LIMIT,
                       &output, error) || !vr_json_root_is_object(output) ||
        !build_evidence(transaction, task_id, render_id, dubbing_id, request, output,
                        &evidence, &evidence_length, error)) goto done;
    parameters[0] = operation_key;
    parameters[1] = VR_HISTORICAL_P2_ENGINE;
    parameters[2] = task_id;
    parameters[3] = evidence;
    parameters[4] = execution_id;
    parameters[5] = reason;
    if (!command_one(transaction, insert_operation, 6, parameters, error)) goto done;
    parameters[0] = render_id;
    if (!command_one(transaction, render_update, 1, parameters, error)) goto done;
    parameters[0] = dubbing_id;
    if (!command_one(transaction, dubbing_update, 1, parameters, error)) goto done;
    okay = vr_db_transaction_commit(transaction, error);
    transaction = NULL;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_json_document_free(request);
    vr_json_document_free(output);
    free(render_request);
    free(dubbing_output);
    free(evidence);
    (void)evidence_length;
    return okay;
}

typedef struct {
    char id[37];
    char task[37];
    char render[37];
    char dubbing[37];
    char token[37];
    char owner[64];
    char *proof_json;
} historical_claim;

static bool enabled(void) {
    const char *outbox = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    const char *management = getenv("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE");
    const char *allow_v1 = getenv("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL");
    return outbox != NULL && strcmp(outbox, "true") == 0 &&
        management != NULL && (strcmp(management, "true") == 0 || strcmp(management, "1") == 0) &&
        !(allow_v1 != NULL && (strcmp(allow_v1, "true") == 0 || strcmp(allow_v1, "1") == 0));
}

static bool read_boolean(const vr_db_result *result, size_t row, size_t column,
                         bool *value, vr_error *error) {
    char text[16];
    bool ignored_null = false;
    if (!copy_cell(result, row, column, text, sizeof(text), false, &ignored_null, error)) return false;
    if (strcmp(text, "t") == 0 || strcmp(text, "true") == 0) {
        *value = true;
        return true;
    }
    if (strcmp(text, "f") == 0 || strcmp(text, "false") == 0) {
        *value = false;
        return true;
    }
    vr_error_set(error, VR_ERROR_INTERNAL, "invalid historical P2 database flag");
    return false;
}

static bool task_eligible(vr_db_transaction *transaction, const char *task_id,
                          bool *eligible, vr_error *error) {
    static const char task_query[] =
        "SELECT runtime_owner='rust' AND status::text NOT IN ('canceled','publishing')"
        " FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char blocked_query[] =
        "SELECT EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1::uuid AND state"
        " NOT IN ('succeeded','failed','canceled','completed','launch_failed')) OR"
        " EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1::uuid"
        " AND state::text IN ('draft','submitting','unknown'))";
    vr_db_result *result = NULL;
    bool okay = false;
    *eligible = false;
    if (!query(transaction, task_query, 1, (const char *const[]){task_id}, &result, error)) return false;
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        return true;
    }
    bool task_ok = false;
    if (!read_boolean(result, 0U, 0U, &task_ok, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!task_ok) {
        okay = true;
        goto done;
    }
    if (!query(transaction, blocked_query, 1, (const char *const[]){task_id}, &result, error)) goto done;
    bool blocked = false;
    if (vr_db_result_rows(result) != 1U || !read_boolean(result, 0U, 0U, &blocked, error)) goto done;
    *eligible = !blocked;
    okay = true;
done:
    vr_db_result_free(result);
    return okay;
}

static bool fail_claim(vr_db_transaction *transaction, const historical_claim *claim,
                       const char *owner, const char *message, vr_error *error) {
    static const char render_update[] =
        "UPDATE render_jobs SET status='failed',error_message=$3,lease_owner=NULL,"
        "lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid"
        " AND task_id=$4::uuid AND lease_owner IS NOT DISTINCT FROM $2"
        " AND status IN ('queued','running')";
    static const char dubbing_update[] =
        "UPDATE dubbing_jobs SET status='failed',error_message=$3,lease_owner=NULL,"
        "lease_until=NULL,updated_at=now() WHERE id=$1::uuid AND task_id=$4::uuid"
        " AND lease_owner IS NOT DISTINCT FROM $2 AND status='rendering'";
    static const char operation_update[] =
        "UPDATE operation_inbox SET status='failed',last_error=$2,lease_owner=NULL,"
        "lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND runtime_engine=$3 AND status IN ('pending','running')"
        " AND lease_owner IS NOT DISTINCT FROM $4";
    const char *render_parameters[] = {claim->render, owner, message, claim->task};
    const char *dubbing_parameters[] = {claim->dubbing, owner, message, claim->task};
    if (!command_one(transaction, render_update, 4, render_parameters, error) &&
        (error == NULL || error->code != VR_ERROR_CONFLICT)) return false;
    if (!command_one(transaction, dubbing_update, 4, dubbing_parameters, error) &&
        (error == NULL || error->code != VR_ERROR_CONFLICT)) return false;
    if (!command_one(transaction, operation_update, 4,
            (const char *const[]){claim->id, message, VR_HISTORICAL_P2_ENGINE, owner}, error) &&
        (error == NULL || error->code != VR_ERROR_CONFLICT)) return false;
    vr_error_clear(error);
    return true;
}

static bool claim_rows_lock(vr_db_transaction *transaction,
                            const historical_claim *claim, bool *locked,
                            vr_error *error) {
    static const char task_query[] = "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char render_query[] =
        "SELECT status='running' AND lease_owner=$2 AND lease_until>now()"
        " FROM render_jobs WHERE id=$1::uuid AND task_id=$3::uuid FOR UPDATE";
    static const char dubbing_query[] =
        "SELECT status='rendering' AND lease_owner=$2 AND lease_until>now()"
        " FROM dubbing_jobs WHERE id=$1::uuid AND task_id=$3::uuid FOR UPDATE";
    static const char operation_query[] =
        "SELECT status='running' AND lease_owner=$2 AND lease_token=$3::uuid"
        " AND lease_until>now() FROM operation_inbox WHERE id=$1::uuid"
        " AND runtime_engine=$4 FOR UPDATE";
    vr_db_result *result = NULL;
    bool render_locked, dubbing_locked, operation_locked;
    *locked = false;
    if (!query(transaction, task_query, 1, (const char *const[]){claim->task}, &result, error)) return false;
    bool task_exists = vr_db_result_rows(result) == 1U;
    vr_db_result_free(result);
    result = NULL;
    if (!task_exists) return true;
    if (!query(transaction, render_query, 3,
            (const char *const[]){claim->render, claim->owner, claim->task}, &result, error) ||
        vr_db_result_rows(result) != 1U || !read_boolean(result, 0U, 0U, &render_locked, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!query(transaction, dubbing_query, 3,
            (const char *const[]){claim->dubbing, claim->owner, claim->task}, &result, error) ||
        vr_db_result_rows(result) != 1U || !read_boolean(result, 0U, 0U, &dubbing_locked, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!query(transaction, operation_query, 4,
            (const char *const[]){claim->id, claim->owner, claim->token, VR_HISTORICAL_P2_ENGINE},
            &result, error) || vr_db_result_rows(result) != 1U ||
        !read_boolean(result, 0U, 0U, &operation_locked, error)) goto done;
    *locked = render_locked && dubbing_locked && operation_locked;
done:
    vr_db_result_free(result);
    return error == NULL || error->code == VR_ERROR_NONE;
}

/* COMMIT consumes the transaction, even on an uncertain write. */
static bool commit_transaction(vr_db_transaction **transaction, vr_error *error) {
    vr_db_transaction *committing = *transaction;
    *transaction = NULL;
    return vr_db_transaction_commit(committing, error);
}

static bool set_resident_timeout(vr_db_transaction *transaction, bool resident, vr_error *error) {
    if (!resident) return true;
    vr_db_result *result = NULL;
    bool okay = query(transaction, "SET LOCAL statement_timeout = '3s'", 0, NULL, &result, error);
    vr_db_result_free(result);
    return okay;
}

static bool stop_requested(const volatile sig_atomic_t *stop) {
    return stop != NULL && *stop != 0;
}

static bool commit_claim(vr_db_transaction **transaction,
                         const volatile sig_atomic_t *stop, vr_error *error) {
    /* After the COMMIT boundary, never assume a timeout means rollback. */
    return !stop_requested(stop) && commit_transaction(transaction, error);
}

static bool claim_historical_p2(vr_db_pool *database, historical_claim *claim,
                                const volatile sig_atomic_t *stop,
                                bool *claimed, vr_error *error) {
    static const char queue_lock[] =
        "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))";
    static const char paused_query[] =
        "SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings"
        " WHERE key='workflow.global_pause'),false)::text";
    static const char lane_lock[] = "SELECT pg_try_advisory_xact_lock(841019327::bigint)::text";
    static const char select_operation[] =
        "SELECT id::text,task_id::text,request_json::text,status,lease_owner,"
        "COALESCE(lease_until<=now(),false)::text,gen_random_uuid()::text"
        " FROM operation_inbox WHERE runtime_engine=$1 AND (status='pending' OR"
        " (status='running' AND lease_until<=now())) ORDER BY updated_at,id LIMIT 1";
    static const char render_query[] =
        "SELECT status,lease_owner,request_json::text FROM render_jobs"
        " WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char dubbing_query[] =
        "SELECT status,lease_owner,output_json::text FROM dubbing_jobs"
        " WHERE id=$1::uuid AND task_id=$2::uuid FOR UPDATE";
    static const char operation_lock[] =
        "SELECT status,lease_owner,COALESCE(lease_until<=now(),false)::text"
        " FROM operation_inbox WHERE id=$1::uuid AND runtime_engine=$2 FOR UPDATE";
    static const char busy_query[] =
        "SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine=$1"
        " AND status='running' AND lease_until>now())";
    static const char operation_claim[] =
        "UPDATE operation_inbox SET status='running',lease_owner=$2,lease_token=$3::uuid,"
        "lease_until=now()+$4::int*interval '1 second',heartbeat_at=now(),"
        "attempt_count=attempt_count+1,started_at=now(),updated_at=now() WHERE id=$1::uuid";
    static const char render_claim[] =
        "UPDATE render_jobs SET status='running',lease_owner=$2,"
        "lease_until=now()+$3::int*interval '1 second',heartbeat_at=now(),started_at=now(),"
        "updated_at=now() WHERE id=$1::uuid";
    static const char dubbing_claim[] =
        "UPDATE dubbing_jobs SET lease_owner=$2,lease_until=now()+$3::int*interval '1 second',"
        "heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[4];
    char operation_status[48], old_owner[128], expired_text[16];
    char render_status[48], dubbing_status[48];
    char *render_request = NULL, *dubbing_output = NULL;
    bool ignored_null = false;
    bool paused, lane_open, expired, eligible;
    bool okay = false;
    vr_json_document *proof_doc = NULL;
    vr_json_document *render_doc = NULL;
    vr_json_document *dubbing_doc = NULL;
    char *current_evidence = NULL;
    size_t current_evidence_length = 0U;
    *claimed = false;
    memset(claim, 0, sizeof(*claim));
    if (stop_requested(stop)) return true;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    if (!set_resident_timeout(transaction, stop != NULL, error)) goto done;
    if (!query(transaction, queue_lock, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!query(transaction, paused_query, 0, NULL, &result, error) ||
        !read_boolean(result, 0U, 0U, &paused, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (paused || stop_requested(stop)) goto no_claim;
    if (!query(transaction, lane_lock, 0, NULL, &result, error) ||
        !read_boolean(result, 0U, 0U, &lane_open, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!lane_open) goto no_claim;
    if (!query(transaction, select_operation, 1,
            (const char *const[]){VR_HISTORICAL_P2_ENGINE}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 0U) goto no_claim;
    if (!copy_cell(result, 0U, 0U, claim->id, sizeof(claim->id), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, claim->task, sizeof(claim->task), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 3U, operation_status, sizeof(operation_status), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 4U, old_owner, sizeof(old_owner), true, &ignored_null, error) ||
        !copy_cell(result, 0U, 5U, expired_text, sizeof(expired_text), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 6U, claim->token, sizeof(claim->token), false, &ignored_null, error)) goto done;
    claim->proof_json = copy_cell_alloc(result, 0U, 2U, error);
    if (claim->proof_json == NULL) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_json_parse(claim->proof_json, strlen(claim->proof_json), VR_HISTORICAL_P2_JSON_LIMIT,
                       &proof_doc, error) || !vr_json_root_is_object(proof_doc)) {
        historical_conflict(error, "incomplete historical P2 recovery proof");
        goto done;
    }
    const char *render_text = NULL, *dubbing_text = NULL;
    size_t render_length = 0U, dubbing_length = 0U;
    if (!vr_json_object_string(proof_doc, "render_id", &render_text, &render_length) ||
        !canonical_uuid(render_text, render_length, claim->render) ||
        !vr_json_object_string(proof_doc, "dubbing_id", &dubbing_text, &dubbing_length) ||
        !canonical_uuid(dubbing_text, dubbing_length, claim->dubbing)) {
        historical_conflict(error, "invalid historical P2 identity");
        goto done;
    }
    vr_json_document_free(proof_doc);
    proof_doc = NULL;
    int owner_length = snprintf(claim->owner, sizeof(claim->owner), "rust-p2:%s", claim->token);
    if (owner_length < 0 || (size_t)owner_length >= sizeof(claim->owner)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create historical P2 lease owner");
        goto done;
    }
    if (!task_eligible(transaction, claim->task, &eligible, error)) goto done;
    parameters[0] = claim->render;
    parameters[1] = claim->task;
    if (!query(transaction, render_query, 2, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, render_status, sizeof(render_status), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, old_owner, sizeof(old_owner), true, &ignored_null, error)) goto done;
    bool render_has_owner = !vr_db_result_is_null(result, 0U, 1U);
    render_request = copy_cell_alloc(result, 0U, 2U, error);
    if (render_request == NULL) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = claim->dubbing;
    parameters[1] = claim->task;
    if (!query(transaction, dubbing_query, 2, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, dubbing_status, sizeof(dubbing_status), false, &ignored_null, error)) goto done;
    bool dubbing_has_owner = !vr_db_result_is_null(result, 0U, 1U);
    dubbing_output = copy_cell_alloc(result, 0U, 2U, error);
    if (dubbing_output == NULL) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = claim->id;
    parameters[1] = VR_HISTORICAL_P2_ENGINE;
    if (!query(transaction, operation_lock, 2, parameters, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, operation_status, sizeof(operation_status), false, &ignored_null, error) ||
        !copy_cell(result, 0U, 1U, old_owner, sizeof(old_owner), true, &ignored_null, error) ||
        !copy_cell(result, 0U, 2U, expired_text, sizeof(expired_text), false, &ignored_null, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (stop_requested(stop)) goto no_claim;
    expired = strcmp(expired_text, "t") == 0 || strcmp(expired_text, "true") == 0;
    if (strcmp(operation_status, "running") == 0 && expired) {
        if (!fail_claim(transaction, claim, old_owner[0] == '\0' ? NULL : old_owner,
                        "historical P2 worker lease expired", error) ||
            !commit_claim(&transaction, stop, error)) goto done;
        okay = true;
        goto done;
    }
    if (strcmp(operation_status, "pending") != 0) goto no_claim;
    if (!vr_json_parse(render_request, strlen(render_request), VR_HISTORICAL_P2_JSON_LIMIT,
                       &render_doc, error) || !vr_json_root_is_object(render_doc) ||
        !vr_json_parse(dubbing_output, strlen(dubbing_output), VR_HISTORICAL_P2_JSON_LIMIT,
                       &dubbing_doc, error) || !vr_json_root_is_object(dubbing_doc)) {
        historical_conflict(error, "historical P2 eligibility or media evidence changed");
        vr_error_clear(error);
        eligible = false;
    }
    bool eligible_rows = eligible && strcmp(render_status, "queued") == 0 &&
        strcmp(dubbing_status, "rendering") == 0 && !render_has_owner && !dubbing_has_owner;
    if (eligible_rows && !build_evidence(transaction, claim->task, claim->render,
            claim->dubbing, render_doc, dubbing_doc, &current_evidence,
            &current_evidence_length, error)) {
        vr_error_clear(error);
        eligible_rows = false;
    }
    if (eligible_rows) {
        vr_json_document *pinned_doc = NULL, *current_doc = NULL;
        bool proof_matches = vr_json_parse(claim->proof_json, strlen(claim->proof_json),
                VR_HISTORICAL_P2_JSON_LIMIT, &pinned_doc, error) &&
            vr_json_parse(current_evidence, current_evidence_length,
                VR_HISTORICAL_P2_JSON_LIMIT, &current_doc, error);
        if (proof_matches) {
            vr_json_value pinned_root = vr_json_root_value(pinned_doc);
            vr_json_value current_root = vr_json_root_value(current_doc);
            vr_json_value pinned_files = vr_json_object_get_value(pinned_doc, pinned_root, "files");
            vr_json_value current_files = vr_json_object_get_value(current_doc, current_root, "files");
            vr_json_value pinned_profile = vr_json_object_get_value(pinned_doc, pinned_root, "profile");
            vr_json_value current_profile = vr_json_object_get_value(current_doc, current_root, "profile");
            char *pinned_files_json = NULL, *current_files_json = NULL;
            char *pinned_profile_json = NULL, *current_profile_json = NULL;
            size_t ignored_length = 0U;
            proof_matches = vr_json_value_write(pinned_doc, pinned_files, VR_HISTORICAL_P2_JSON_LIMIT,
                    &pinned_files_json, &ignored_length, error) &&
                vr_json_value_write(current_doc, current_files, VR_HISTORICAL_P2_JSON_LIMIT,
                    &current_files_json, &ignored_length, error) &&
                vr_json_value_write(pinned_doc, pinned_profile, VR_HISTORICAL_P2_JSON_LIMIT,
                    &pinned_profile_json, &ignored_length, error) &&
                vr_json_value_write(current_doc, current_profile, VR_HISTORICAL_P2_JSON_LIMIT,
                    &current_profile_json, &ignored_length, error) &&
                strcmp(pinned_files_json, current_files_json) == 0 &&
                strcmp(pinned_profile_json, current_profile_json) == 0;
            free(pinned_files_json);
            free(current_files_json);
            free(pinned_profile_json);
            free(current_profile_json);
        }
        vr_json_document_free(pinned_doc);
        vr_json_document_free(current_doc);
        if (!proof_matches) {
            vr_error_clear(error);
            eligible_rows = false;
        }
    }
    vr_json_document_free(render_doc);
    render_doc = NULL;
    vr_json_document_free(dubbing_doc);
    dubbing_doc = NULL;
    if (stop_requested(stop)) goto no_claim;
    if (!eligible_rows) {
        vr_error_clear(error);
        if (!fail_claim(transaction, claim, NULL,
                "historical P2 eligibility or media evidence changed", error) ||
            !commit_claim(&transaction, stop, error)) goto done;
        okay = true;
        goto done;
    }
    if (!query(transaction, busy_query, 1,
            (const char *const[]){VR_HISTORICAL_P2_ENGINE}, &result, error)) goto done;
    bool busy = false;
    if (vr_db_result_rows(result) != 1U || !read_boolean(result, 0U, 0U, &busy, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (busy || stop_requested(stop)) goto no_claim;
    char lease[16];
    (void)snprintf(lease, sizeof(lease), "%d", VR_HISTORICAL_P2_LEASE_SECONDS);
    if (!command_one(transaction, operation_claim, 4,
            (const char *const[]){claim->id, claim->owner, claim->token, lease}, error) ||
        !command_one(transaction, render_claim, 3,
            (const char *const[]){claim->render, claim->owner, lease}, error) ||
        !command_one(transaction, dubbing_claim, 3,
            (const char *const[]){claim->dubbing, claim->owner, lease}, error) ||
        !commit_claim(&transaction, stop, error)) goto done;
    *claimed = true;
    okay = true;
    goto done;
no_claim:
    vr_db_result_free(result);
    result = NULL;
    vr_db_transaction_rollback(transaction);
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_json_document_free(proof_doc);
    vr_json_document_free(render_doc);
    vr_json_document_free(dubbing_doc);
    free(current_evidence);
    free(render_request);
    free(dubbing_output);
    if (!*claimed) {
        free(claim->proof_json);
        claim->proof_json = NULL;
    }
    return okay || (stop_requested(stop) && error->code == VR_ERROR_NONE);
}

typedef struct {
    char *key;
    char sha[65];
    uint64_t size;
    bool has_size;
} historical_file;

static void free_historical_files(historical_file files[3]) {
    for (size_t i = 0U; i < 3U; ++i) free(files[i].key);
}

static char *json_string_copy(const vr_json_document *document, vr_json_value value,
                              size_t maximum, size_t *length_out,
                              vr_error *error) {
    const char *text;
    size_t length;
    if (!string_value(document, value, &text, &length) || length == 0U ||
        length > maximum || !vr_storage_key_valid(text, length)) {
        historical_conflict(error, "historical P2 media key is invalid");
        return NULL;
    }
    char *copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy historical P2 media key");
        return NULL;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    if (length_out != NULL) *length_out = length;
    return copy;
}

static bool parse_historical_files(const vr_json_document *proof,
                                   historical_file files[3],
                                   vr_error *error) {
    vr_json_value root = vr_json_root_value(proof);
    vr_json_value array = vr_json_object_get_value(proof, root, "files");
    if (!vr_json_value_is_array(proof, array) || vr_json_value_size(proof, array) != 3U) {
        historical_conflict(error, "invalid pinned P2 files");
        return false;
    }
    memset(files, 0, sizeof(*files) * 3U);
    for (size_t i = 0U; i < 3U; ++i) {
        vr_json_value item = vr_json_array_get_value(proof, array, i);
        vr_json_value key = vr_json_object_get_value(proof, item, "key");
        vr_json_value sha = vr_json_object_get_value(proof, item, "sha256");
        vr_json_value size = vr_json_object_get_value(proof, item, "size");
        const char *sha_text;
        size_t sha_length;
        files[i].key = json_string_copy(proof, key, 2048U, NULL, error);
        if (files[i].key == NULL || !string_value(proof, sha, &sha_text, &sha_length) ||
            sha_length != 64U) {
            historical_conflict(error, "invalid pinned P2 files");
            return false;
        }
        for (size_t j = 0U; j < sha_length; ++j) {
            if (!isxdigit((unsigned char)sha_text[j])) {
                historical_conflict(error, "invalid pinned P2 files");
                return false;
            }
        }
        memcpy(files[i].sha, sha_text, 64U);
        files[i].sha[64] = '\0';
        if (size != NULL) {
            uint64_t parsed;
            if (!vr_json_value_is_null(proof, size)) {
                if (!vr_json_value_u64(proof, size, &parsed) || parsed == 0U || parsed > INT64_MAX) {
                    historical_conflict(error, "invalid pinned P2 files");
                    return false;
                }
                files[i].size = parsed;
                files[i].has_size = true;
            }
        }
    }
    if (!files[0].has_size || !files[1].has_size) {
        historical_conflict(error, "invalid pinned P2 files");
        return false;
    }
    return true;
}

static char *storage_path(const char *root, const char *key, vr_error *error) {
    size_t root_length = strlen(root);
    size_t key_length = strlen(key);
    bool slash = root_length != 0U && root[root_length - 1U] == '/';
    if (!vr_storage_key_valid(key, key_length) || root_length > 8192U || key_length > 2048U) {
        historical_conflict(error, "historical P2 storage path is invalid");
        return NULL;
    }
    char *path = malloc(root_length + key_length + (slash ? 1U : 2U));
    if (path == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate historical P2 storage path");
        return NULL;
    }
    (void)snprintf(path, root_length + key_length + (slash ? 1U : 2U),
                   slash ? "%s%s" : "%s/%s", root, key);
    return path;
}

static int open_storage_parent(const char *root, const char *key,
                               char leaf[256], vr_error *error) {
    size_t key_length = strlen(key);
    char *parent = NULL;
    char *slash;
    int descriptor = -1;
    if (!vr_storage_key_valid(key, key_length) || key_length > 2048U) {
        historical_conflict(error, "historical P2 storage path is invalid");
        return -1;
    }
    parent = strdup(key);
    if (parent == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate historical P2 storage path");
        return -1;
    }
    slash = strrchr(parent, '/');
    if (slash == NULL || slash[1] == '\0' || strlen(slash + 1) >= 256U) {
        free(parent);
        historical_conflict(error, "historical P2 storage path is invalid");
        return -1;
    }
    (void)snprintf(leaf, 256U, "%s", slash + 1);
    *slash = '\0';
    descriptor = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0) {
        free(parent);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "historical P2 storage root is unavailable");
        return -1;
    }
    char *segment = parent;
    for (;;) {
        char *next = strchr(segment, '/');
        if (next != NULL) *next = '\0';
        if (mkdirat(descriptor, segment, 0750) != 0 && errno != EEXIST) {
            (void)close(descriptor);
            free(parent);
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to create historical P2 output directory");
            return -1;
        }
        int child = openat(descriptor, segment,
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (child < 0) {
            (void)close(descriptor);
            free(parent);
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "historical P2 output directory is unsafe");
            return -1;
        }
        (void)close(descriptor);
        descriptor = child;
        if (next == NULL) break;
        segment = next + 1;
    }
    free(parent);
    return descriptor;
}

static bool create_output_file(const char *root, const char *key, vr_error *error) {
    char leaf[256];
    int parent = open_storage_parent(root, key, leaf, error);
    if (parent < 0) return false;
    int file = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) {
        (void)close(parent);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to create historical P2 temporary output");
        return false;
    }
    (void)close(file);
    (void)close(parent);
    return true;
}

static void remove_storage_file(const char *root, const char *key) {
    vr_error ignored;
    char leaf[256];
    int parent = open_storage_parent(root, key, leaf, &ignored);
    if (parent < 0) return;
    (void)unlinkat(parent, leaf, 0);
    (void)close(parent);
}

static bool rename_storage_file(const char *root, const char *source,
                                const char *destination, vr_error *error) {
    char source_leaf[256], destination_leaf[256];
    int source_parent = open_storage_parent(root, source, source_leaf, error);
    if (source_parent < 0) return false;
    int destination_parent = open_storage_parent(root, destination, destination_leaf, error);
    if (destination_parent < 0) {
        (void)close(source_parent);
        return false;
    }
    bool okay = renameat(source_parent, source_leaf, destination_parent, destination_leaf) == 0;
    if (!okay) vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to settle historical P2 output file");
    if (okay && fsync(destination_parent) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to sync historical P2 output directory");
        okay = false;
    }
    (void)close(source_parent);
    (void)close(destination_parent);
    return okay;
}

typedef struct {
    const volatile sig_atomic_t *stop;
    vr_db_pool *database;
    const historical_claim *claim;
    double next_renewal;
    double drain_until;
    bool abandon;
} historical_attempt;

static bool drain_progress(historical_attempt *attempt, vr_error *error);
static bool media_progress(void *context, vr_error *error);

/* Keep the group leader unreaped until the group has been signalled. */
static void kill_media_child(pid_t child, bool resident) {
    if (resident) (void)kill(-child, SIGKILL);
    (void)kill(child, SIGKILL);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
}

static bool wait_media_child(pid_t child, historical_attempt *attempt,
                             int *status, vr_error *error) {
    for (;;) {
        siginfo_t info = {0};
        if (!media_progress(attempt, error)) return false;
        if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (info.si_pid != 0) {
            (void)kill(-child, SIGKILL);
            pid_t waited;
            do { waited = waitpid(child, status, 0); } while (waited < 0 && errno == EINTR);
            if (waited == child) return true;
            break;
        }
        (void)poll(NULL, 0, 100);
    }
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to wait for historical P2 media process");
    return false;
}

static bool capture_process(char *const arguments[], historical_attempt *attempt, char **output,
                            size_t *output_length, vr_error *error) {
    int pipe_fds[2] = {-1, -1};
    pid_t child;
    int status = 0;
    size_t used = 0U;
    size_t capacity = 4096U;
    char *buffer = NULL;
    if (!media_progress(attempt, error)) return false;
    if (pipe(pipe_fds) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to create historical P2 probe pipe");
        return false;
    }
    child = fork();
    if (child < 0) {
        (void)close(pipe_fds[0]);
        (void)close(pipe_fds[1]);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to start historical P2 probe");
        return false;
    }
    if (child == 0) {
        if (attempt != NULL && setpgid(0, 0) != 0) _exit(127);
        int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
        (void)dup2(pipe_fds[1], STDOUT_FILENO);
        if (sink >= 0) (void)dup2(sink, STDERR_FILENO);
        (void)close(pipe_fds[0]);
        (void)close(pipe_fds[1]);
        if (sink >= 0) (void)close(sink);
        execvp(arguments[0], arguments);
        _exit(127);
    }
    (void)close(pipe_fds[1]);
    if (attempt != NULL) {
        (void)setpgid(child, child);
        if (fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK) != 0) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to configure historical P2 probe pipe");
            goto failed;
        }
    }
    buffer = malloc(capacity);
    if (buffer == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to read historical P2 probe output");
        goto failed;
    }
    for (;;) {
        char chunk[8192];
        if (!media_progress(attempt, error)) goto failed;
        ssize_t count = read(pipe_fds[0], chunk, sizeof(chunk));
        if (count < 0 && attempt != NULL && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd ready = {.fd = pipe_fds[0], .events = POLLIN};
            (void)poll(&ready, 1, 100);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to read historical P2 probe output");
            goto failed;
        }
        if (count == 0) break;
        size_t bytes = (size_t)count;
        if (bytes > 1024U * 1024U - used) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "historical P2 probe output exceeds its limit");
            goto failed;
        }
        if (used + bytes + 1U > capacity) {
            size_t next_capacity = capacity;
            while (next_capacity < used + bytes + 1U) next_capacity *= 2U;
            char *next = realloc(buffer, next_capacity);
            if (next == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to read historical P2 probe output");
                goto failed;
            }
            buffer = next;
            capacity = next_capacity;
        }
        memcpy(buffer + used, chunk, bytes);
        used += bytes;
    }
    (void)close(pipe_fds[0]);
    pipe_fds[0] = -1;
    if (attempt != NULL) {
        if (!wait_media_child(child, attempt, &status, error)) goto failed;
    } else while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            free(buffer);
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to wait for historical P2 probe");
            return false;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buffer);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "ffprobe cannot parse the historical P2 media");
        return false;
    }
    buffer[used] = '\0';
    *output = buffer;
    *output_length = used;
    return true;
failed:
    if (pipe_fds[0] >= 0) (void)close(pipe_fds[0]);
    kill_media_child(child, attempt != NULL);
    free(buffer);
    return false;
}

static bool probe_media(const char *binary, const char *path,
                        bool require_audio, historical_attempt *attempt, vr_error *error) {
    char *arguments[] = {(char *)binary, "-v", "error", "-show_entries",
        "format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate",
        "-of", "json", (char *)path, NULL};
    char *output = NULL;
    size_t output_length = 0U;
    vr_json_document *document = NULL;
    bool video = false, audio = false, okay = false;
    if (!capture_process(arguments, attempt, &output, &output_length, error)) return false;
    if (!vr_json_parse(output, output_length, 1024U * 1024U, &document, error) ||
        !vr_json_root_is_object(document)) {
        historical_conflict(error, "invalid ffprobe output for historical P2 media");
        goto done;
    }
    vr_json_value root = vr_json_root_value(document);
    vr_json_value format = vr_json_object_get_value(document, root, "format");
    vr_json_value duration_value = vr_json_object_get_value(document, format, "duration");
    const char *duration_text = NULL;
    size_t duration_length = 0U;
    double duration = 0.0;
    if (!string_value(document, duration_value, &duration_text, &duration_length) ||
        duration_length == 0U || duration_length >= 64U) {
        historical_conflict(error, "media missing a valid video stream or duration");
        goto done;
    }
    char duration_copy[64];
    memcpy(duration_copy, duration_text, duration_length);
    duration_copy[duration_length] = '\0';
    char *end = NULL;
    errno = 0;
    duration = strtod(duration_copy, &end);
    if (errno != 0 || end == duration_copy || *end != '\0' || !isfinite(duration) || duration < 0.1) {
        historical_conflict(error, "media missing a valid video stream or duration");
        goto done;
    }
    vr_json_value streams = vr_json_object_get_value(document, root, "streams");
    if (!vr_json_value_is_array(document, streams)) {
        historical_conflict(error, "ffprobe video stream missing");
        goto done;
    }
    size_t count = vr_json_value_size(document, streams);
    for (size_t i = 0U; i < count; ++i) {
        vr_json_value stream = vr_json_array_get_value(document, streams, i);
        const char *type;
        size_t type_length;
        if (!string_value(document, vr_json_object_get_value(document, stream, "codec_type"),
                          &type, &type_length)) continue;
        if (type_length == 5U && memcmp(type, "video", 5U) == 0) video = true;
        if (type_length == 5U && memcmp(type, "audio", 5U) == 0) audio = true;
    }
    if (!video || (require_audio && !audio)) {
        historical_conflict(error, require_audio
            ? "historical P2 output has no audio"
            : "media missing a valid video stream or duration");
        goto done;
    }
    okay = true;
done:
    vr_json_document_free(document);
    free(output);
    return okay;
}

static bool renew_claim(vr_db_pool *database, const historical_claim *claim,
                        bool resident, vr_error *error) {
    static const char operation_update[] =
        "UPDATE operation_inbox SET lease_until=now()+$2::int*interval '1 second',"
        "heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid";
    static const char render_update[] =
        "UPDATE render_jobs SET lease_until=now()+$2::int*interval '1 second',"
        "heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid";
    static const char dubbing_update[] =
        "UPDATE dubbing_jobs SET lease_until=now()+$2::int*interval '1 second',"
        "heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    bool locked = false, eligible = false;
    char lease[16];
    bool okay = false;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    if (!set_resident_timeout(transaction, resident, error)) goto done;
    if (!claim_rows_lock(transaction, claim, &locked, error)) goto done;
    if (!locked) {
        historical_conflict(error, "historical P2 lease lost");
        goto done;
    }
    if (!task_eligible(transaction, claim->task, &eligible, error)) goto done;
    if (!eligible) {
        historical_conflict(error, "historical P2 task is no longer eligible");
        goto done;
    }
    (void)snprintf(lease, sizeof(lease), "%d", VR_HISTORICAL_P2_LEASE_SECONDS);
    if (!command_one(transaction, operation_update, 2,
            (const char *const[]){claim->id, lease}, error) ||
        !command_one(transaction, render_update, 2,
            (const char *const[]){claim->render, lease}, error) ||
        !command_one(transaction, dubbing_update, 2,
            (const char *const[]){claim->dubbing, lease}, error) ||
        !commit_transaction(&transaction, error)) goto done;
    okay = true;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

static double monotonic_seconds(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0.0;
    return (double)now.tv_sec + (double)now.tv_nsec / 1000000000.0;
}

static bool drain_progress(historical_attempt *attempt, vr_error *error) {
    if (attempt == NULL) return true;
    if (attempt->abandon) return false;
    if (!stop_requested(attempt->stop)) return true;
    double now = monotonic_seconds();
    if (attempt->drain_until == 0.0) attempt->drain_until = now + 5.0;
    if (now > 0.0 && now < attempt->drain_until) return true;
    attempt->abandon = true;
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "historical P2 shutdown drain expired; lease retained");
    return false;
}

static bool media_progress(void *context, vr_error *error) {
    historical_attempt *attempt = context;
    if (!drain_progress(attempt, error)) return false;
    if (attempt == NULL || stop_requested(attempt->stop)) return true;
    if (monotonic_seconds() >= attempt->next_renewal) {
        if (!renew_claim(attempt->database, attempt->claim, true, error)) {
            /* An unconfirmed/lost lease is not an encoding failure. */
            attempt->abandon = true;
            return false;
        }
        attempt->next_renewal = monotonic_seconds() + 30.0;
    }
    return drain_progress(attempt, error);
}

static bool media_sha256(const char *root, const char *key, char sha[65],
                         uint64_t *size, historical_attempt *attempt, vr_error *error) {
    if (attempt == NULL) return vr_storage_file_sha256(root, key, sha, size, error);
    int fd = vr_storage_open_file(root, key, size, error);
    if (fd < 0) return false;
    bool okay = vr_storage_fd_sha256_controlled(fd, sha, size, media_progress, attempt, error);
    (void)close(fd);
    return okay;
}

static bool run_ffmpeg_leased(vr_db_pool *database, const historical_claim *claim,
                              const char *binary, char *const arguments[],
                              historical_attempt *attempt, vr_error *error) {
    if (attempt != NULL && stop_requested(attempt->stop)) {
        attempt->abandon = true;
        return false;
    }
    if (!media_progress(attempt, error)) return false;
    pid_t child = fork();
    int status = 0;
    double next_renewal = monotonic_seconds() + 30.0;
    if (child < 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to start historical P2 FFmpeg process");
        return false;
    }
    if (child == 0) {
        if (attempt != NULL && setpgid(0, 0) != 0) _exit(127);
        int sink = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (sink >= 0) {
            (void)dup2(sink, STDIN_FILENO);
            (void)dup2(sink, STDOUT_FILENO);
            (void)dup2(sink, STDERR_FILENO);
            (void)close(sink);
        }
        execvp(binary, arguments);
        _exit(127);
    }
    if (attempt != NULL) {
        (void)setpgid(child, child);
        if (!wait_media_child(child, attempt, &status, error)) {
            kill_media_child(child, true);
            return false;
        }
    } else for (;;) {
        pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child) break;
        if (waited < 0 && errno != EINTR) {
            (void)kill(child, SIGKILL);
            (void)waitpid(child, NULL, 0);
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to wait for historical P2 FFmpeg process");
            return false;
        }
        if (monotonic_seconds() >= next_renewal) {
            if (!renew_claim(database, claim, false, error)) {
                (void)kill(child, SIGKILL);
                (void)waitpid(child, NULL, 0);
                return false;
            }
            next_renewal = monotonic_seconds() + 30.0;
        }
        struct timespec pause_for = {.tv_sec = 1, .tv_nsec = 0};
        while (nanosleep(&pause_for, &pause_for) != 0 && errno == EINTR) {}
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "historical P2 FFmpeg encoding failed");
        return false;
    }
    return true;
}

static bool allowed_preset(const char *preset, size_t length) {
    static const char *const options[] = {
        "ultrafast", "superfast", "veryfast", "faster", "fast", "medium",
        "slow", "slower", "veryslow", "placebo"
    };
    for (size_t i = 0U; i < sizeof(options) / sizeof(options[0]); ++i) {
        if (strlen(options[i]) == length && memcmp(options[i], preset, length) == 0) return true;
    }
    return false;
}

static bool subtitle_filter(const char *path, char **filter, vr_error *error) {
    size_t length = strlen(path);
    for (size_t i = 0U; i < length; ++i) {
        if (strchr("':[],;\\\n\r=", path[i]) != NULL) {
            historical_conflict(error, "subtitle path contains FFmpeg filter syntax");
            return false;
        }
    }
    *filter = malloc(length + sizeof("subtitles="));
    if (*filter == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate FFmpeg subtitle filter");
        return false;
    }
    (void)snprintf(*filter, length + sizeof("subtitles="), "subtitles=%s", path);
    return true;
}

static bool ffmpeg_arguments(const vr_json_document *proof,
                             const char *video, const char *audio,
                             const char *destination,
                             char *filter, char crf_text[8], char preset_text[32],
                             char *arguments[40], vr_error *error) {
    vr_json_value root = vr_json_root_value(proof);
    vr_json_value profile = vr_json_object_get_value(proof, root, "profile");
    const char *codec_text;
    size_t codec_length;
    vr_json_value codec_value = vr_json_object_get_value(proof, profile, "video_codec");
    vr_json_value crf_value = vr_json_object_get_value(proof, profile, "video_crf");
    vr_json_value preset_value = vr_json_object_get_value(proof, profile, "video_preset");
    const char *preset = NULL;
    size_t preset_length = 0U;
    const char *codec;
    const char *encoder;
    uint64_t crf = 23U;
    size_t index = 0U;
    if (!vr_json_value_is_object(proof, profile) ||
        !string_value(proof, codec_value, &codec_text, &codec_length)) {
        historical_conflict(error, "invalid pinned profile");
        return false;
    }
    if ((codec_length == 4U && memcmp(codec_text, "h264", 4U) == 0) ||
        (codec_length == 3U && memcmp(codec_text, "avc", 3U) == 0)) {
        codec = "h264";
        encoder = "libx264";
    } else if ((codec_length == 4U && memcmp(codec_text, "hevc", 4U) == 0) ||
               (codec_length == 4U && memcmp(codec_text, "h265", 4U) == 0)) {
        codec = "hevc";
        encoder = "libx265";
    } else if (codec_length == 3U && memcmp(codec_text, "av1", 3U) == 0) {
        codec = "av1";
        encoder = "libsvtav1";
        crf = 24U;
    } else {
        historical_conflict(error, "unsupported requested video codec");
        return false;
    }
    if (crf_value != NULL && !vr_json_value_is_null(proof, crf_value)) {
        if (!vr_json_value_u64(proof, crf_value, &crf) || crf > UINT8_MAX) {
            historical_conflict(error, "invalid pinned video CRF");
            return false;
        }
    }
    uint64_t maximum_crf = strcmp(codec, "av1") == 0 ? 63U : 51U;
    if (crf > maximum_crf) crf = maximum_crf;
    (void)snprintf(crf_text, 8U, "%" PRIu64, crf);
    if (preset_value != NULL && !vr_json_value_is_null(proof, preset_value) &&
        !string_value(proof, preset_value, &preset, &preset_length)) {
        historical_conflict(error, "invalid pinned video preset");
        return false;
    }
    const char *chosen_preset = "medium";
    char numeric_preset[128];
    if (strcmp(codec, "av1") == 0) {
        long parsed = 4L;
        if (preset != NULL && preset_length <= 1024U) {
            size_t trim_start = 0U, trim_length = 0U;
            if (vr_management_trim_unicode_space(preset, preset_length,
                    &trim_start, &trim_length) && trim_length > 0U && trim_length < sizeof(numeric_preset)) {
                memcpy(numeric_preset, preset + trim_start, trim_length);
                numeric_preset[trim_length] = '\0';
                errno = 0;
                char *end = NULL;
                long candidate = strtol(numeric_preset, &end, 10);
                if (errno == 0 && end != numeric_preset) {
                    while (*end != '\0' && isspace((unsigned char)*end)) ++end;
                    if (*end == '\0') parsed = candidate;
                }
            }
        }
        if (parsed < 0L) parsed = 0L;
        if (parsed > 13L) parsed = 13L;
        (void)snprintf(preset_text, 32U, "%ld", parsed);
    } else if (preset != NULL && allowed_preset(preset, preset_length)) {
        chosen_preset = preset;
    }
    arguments[index++] = (char *)"ffmpeg";
    arguments[index++] = (char *)"-hide_banner";
    arguments[index++] = (char *)"-nostdin";
    arguments[index++] = (char *)"-y";
    arguments[index++] = (char *)"-v";
    arguments[index++] = (char *)"warning";
    arguments[index++] = (char *)"-i";
    arguments[index++] = (char *)video;
    arguments[index++] = (char *)"-i";
    arguments[index++] = (char *)audio;
    arguments[index++] = (char *)"-vf";
    arguments[index++] = filter;
    arguments[index++] = (char *)"-c:v";
    arguments[index++] = (char *)encoder;
    arguments[index++] = (char *)"-crf";
    arguments[index++] = crf_text;
    arguments[index++] = (char *)"-preset";
    arguments[index++] = (char *)(strcmp(codec, "av1") == 0 ? preset_text : chosen_preset);
    arguments[index++] = (char *)"-map";
    arguments[index++] = (char *)"0:v:0";
    arguments[index++] = (char *)"-fps_mode";
    arguments[index++] = (char *)"passthrough";
    arguments[index++] = (char *)"-map";
    arguments[index++] = (char *)"1:a:0";
    arguments[index++] = (char *)"-c:a";
    arguments[index++] = (char *)"copy";
    arguments[index++] = (char *)"-movflags";
    arguments[index++] = (char *)"+faststart";
    arguments[index++] = (char *)destination;
    arguments[index] = NULL;
    return true;
}

static bool encode_claim(vr_db_pool *database, const char *root,
                         const char *ffmpeg_binary, const char *ffprobe_binary,
                         const historical_claim *claim,
                         const vr_json_document *proof, historical_file files[3],
                         const char *temporary_key, const char *temporary_path,
                         char output_sha[65], uint64_t *output_size,
                         historical_attempt *attempt, vr_error *error) {
    char *paths[3] = {NULL, NULL, NULL};
    char *filter = NULL;
    char crf_text[8], preset_text[32] = "4";
    char *arguments[40] = {0};
    bool okay = false;
    for (size_t i = 0U; i < 3U; ++i) {
        char actual_sha[65];
        uint64_t actual_size = 0U;
        if (!media_sha256(root, files[i].key, actual_sha, &actual_size, attempt, error) ||
            actual_size == 0U || strcmp(actual_sha, files[i].sha) != 0 ||
            (files[i].has_size && actual_size != files[i].size)) {
            historical_conflict(error, "historical P2 input checksum mismatch");
            goto done;
        }
        paths[i] = storage_path(root, files[i].key, error);
        if (paths[i] == NULL) goto done;
    }
    if (!probe_media(ffprobe_binary, paths[0], false, attempt, error) ||
        !subtitle_filter(paths[2], &filter, error)) goto done;
    if (!ffmpeg_arguments(proof, paths[0], paths[1], temporary_path,
                          filter, crf_text, preset_text, arguments, error)) goto done;
    arguments[0] = (char *)ffmpeg_binary;
    if (!run_ffmpeg_leased(database, claim, ffmpeg_binary, arguments, attempt, error) ||
        !probe_media(ffprobe_binary, temporary_path, true, attempt, error)) goto done;
    int descriptor = vr_storage_open_file(root, temporary_key, output_size, error);
    if (descriptor < 0) goto done;
    if (fsync(descriptor) != 0) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to sync historical P2 media output");
        goto done;
    }
    (void)close(descriptor);
    if (*output_size == 0U || *output_size > INT64_MAX ||
        !media_sha256(root, temporary_key, output_sha, output_size, attempt, error)) {
        historical_conflict(error, "historical P2 output is invalid");
        goto done;
    }
    okay = true;
done:
    for (size_t i = 0U; i < 3U; ++i) free(paths[i]);
    free(filter);
    return okay;
}

static bool settle_claim(vr_db_pool *database, const char *root,
                         const historical_claim *claim,
                         const char *temporary_key, const char *destination_key,
                         bool encoded, const char *output_sha, uint64_t output_size,
                         historical_attempt *attempt, vr_error *error) {
    static const char asset_id_query[] = "SELECT gen_random_uuid()::text";
    static const char object_insert[] =
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')";
    static const char reference_insert[] =
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'task',$2::uuid,'video_dubbed')";
    static const char asset_insert[] =
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        " VALUES($1::uuid,$2::uuid,'video_dubbed',$3,$4,$5::bigint)";
    static const char render_success[] =
        "UPDATE render_jobs SET status='succeeded',progress=100,error_message=NULL,"
        "lease_owner=NULL,lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid";
    static const char dubbing_success[] =
        "UPDATE dubbing_jobs SET status='succeeded',progress=100,error_message=NULL,"
        "lease_owner=NULL,lease_until=NULL,output_json=jsonb_set(output_json||"
        "jsonb_build_object('video_key',$2::text),'{youdub,stage}','\"done\"'::jsonb),"
        "updated_at=now() WHERE id=$1::uuid";
    static const char operation_success[] =
        "UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object("
        "'asset_id',$2::uuid,'video_key',$3::text,'sha256',$4::text,'size_bytes',$5::bigint,"
        "'historical_dubbing_id',$6::uuid),lease_owner=NULL,lease_token=NULL,lease_until=NULL,"
        "completed_at=now(),finished_at=now(),updated_at=now() WHERE id=$1::uuid"
        " AND runtime_engine='rust-historical-p2-render'";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    bool locked = false, eligible = false;
    bool okay = false;
    char message[256];
    char asset_id[37], size_text[32];
    if (!drain_progress(attempt, error)) return false;
    if (!vr_db_transaction_begin(database, &transaction, error)) return false;
    if (!set_resident_timeout(transaction, attempt != NULL, error)) goto done;
    if (!claim_rows_lock(transaction, claim, &locked, error)) goto done;
    if (!locked) {
        historical_conflict(error, "historical P2 lease lost before settlement");
        goto done;
    }
    if (!encoded) {
        if (attempt != NULL && stop_requested(attempt->stop)) goto done;
        const char *failure = error != NULL && error->message[0] != '\0'
            ? error->message : "historical P2 FFmpeg encoding failed";
        (void)snprintf(message, sizeof(message), "%s", failure);
        vr_error_clear(error);
        if (!fail_claim(transaction, claim, claim->owner, message, error) ||
            !commit_claim(&transaction, attempt == NULL ? NULL : attempt->stop, error)) goto done;
        okay = true;
        goto done;
    }
    if (!task_eligible(transaction, claim->task, &eligible, error)) goto done;
    if (!eligible) {
        if (attempt != NULL && stop_requested(attempt->stop)) goto done;
        historical_conflict(error, "historical P2 task is no longer eligible");
        (void)snprintf(message, sizeof(message), "%s", error->message);
        vr_error_clear(error);
        if (!fail_claim(transaction, claim, claim->owner, message, error) ||
            !commit_claim(&transaction, attempt == NULL ? NULL : attempt->stop, error)) goto done;
        okay = true;
        goto done;
    }
    if (!drain_progress(attempt, error)) goto done;
    if (!rename_storage_file(root, temporary_key, destination_key, error)) goto done;
    if (!query(transaction, asset_id_query, 0, NULL, &result, error) ||
        vr_db_result_rows(result) != 1U ||
        !copy_cell(result, 0U, 0U, asset_id, sizeof(asset_id), false, NULL, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    (void)snprintf(size_text, sizeof(size_text), "%" PRIu64, output_size);
    if (!command_one(transaction, object_insert, 3,
            (const char *const[]){destination_key, output_sha, size_text}, error) ||
        !command_one(transaction, reference_insert, 2,
            (const char *const[]){destination_key, claim->task}, error) ||
        !command_one(transaction, asset_insert, 5,
            (const char *const[]){asset_id, claim->task, destination_key, output_sha, size_text}, error) ||
        !command_one(transaction, render_success, 1,
            (const char *const[]){claim->render}, error) ||
        !command_one(transaction, dubbing_success, 2,
            (const char *const[]){claim->dubbing, destination_key}, error) ||
        !command_one(transaction, operation_success, 6,
            (const char *const[]){claim->id, asset_id, destination_key, output_sha, size_text, claim->dubbing}, error) ||
        !drain_progress(attempt, error) ||
        !commit_transaction(&transaction, error)) goto done;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

static bool render_tick(vr_db_pool *database, const char *storage_root,
                        const char *ffmpeg_binary, const char *ffprobe_binary,
                        const volatile sig_atomic_t *stop, bool *processed, vr_error *error) {
    historical_claim claim = {0};
    bool claimed = false;
    bool own_partial = false;
    bool okay = false;
    vr_json_document *proof = NULL;
    historical_file files[3] = {0};
    char temporary_key[256] = {0}, destination_key[256] = {0};
    char output_sha[65] = {0};
    uint64_t output_size = 0U;
    char *temporary_path = NULL;
    int temporary_key_length, destination_key_length;
    if (database == NULL || storage_root == NULL || ffmpeg_binary == NULL ||
        ffprobe_binary == NULL || processed == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "historical P2 render tick arguments are required");
        return false;
    }
    vr_error_clear(error);
    *processed = false;
    if (!enabled() || stop_requested(stop)) return true;
    historical_attempt state = {.stop = stop, .database = database, .claim = &claim};
    historical_attempt *attempt = stop == NULL ? NULL : &state;
    if (!claim_historical_p2(database, &claim, stop, &claimed, error)) goto done;
    if (!claimed) {
        okay = true;
        goto done;
    }
    if (attempt == NULL) *processed = true;
    if (stop_requested(stop)) {
        okay = true;
        goto done;
    }
    state.next_renewal = monotonic_seconds() + 30.0;
    if (!vr_json_parse(claim.proof_json, strlen(claim.proof_json),
                       VR_HISTORICAL_P2_JSON_LIMIT, &proof, error) ||
        !vr_json_root_is_object(proof) || !parse_historical_files(proof, files, error)) goto settle_failure;
    temporary_key_length = snprintf(temporary_key, sizeof(temporary_key),
        "v2/dubbing/%s/historical-%s-%s.partial.mp4", claim.task, claim.render, claim.token);
    destination_key_length = snprintf(destination_key, sizeof(destination_key),
        "v2/dubbing/%s/historical-%s-%s.mp4", claim.task, claim.render, claim.token);
    if (temporary_key_length < 0 || (size_t)temporary_key_length >= sizeof(temporary_key) ||
        destination_key_length < 0 || (size_t)destination_key_length >= sizeof(destination_key)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format historical P2 output path");
        goto settle_failure;
    }
    temporary_path = storage_path(storage_root, temporary_key, error);
    if (temporary_path == NULL || !create_output_file(storage_root, temporary_key, error)) goto settle_failure;
    own_partial = true;
    if (!encode_claim(database, storage_root, ffmpeg_binary, ffprobe_binary, &claim, proof, files,
            temporary_key, temporary_path, output_sha, &output_size, attempt, error)) goto settle_failure;
    okay = settle_claim(database, storage_root, &claim, temporary_key, destination_key,
                        true, output_sha, output_size, attempt, error);
    if (okay) *processed = true;
    goto done;
settle_failure:
    if (stop_requested(stop)) {
        okay = true;
        goto done;
    }
    if (state.abandon) goto done;
    okay = settle_claim(database, storage_root, &claim, temporary_key, destination_key,
                        false, output_sha, output_size, attempt, error);
    if (okay) *processed = true;
    else if (stop_requested(stop) && error->code == VR_ERROR_NONE) okay = true;
done:
    if (own_partial || (attempt == NULL && temporary_key[0] != '\0'))
        remove_storage_file(storage_root, temporary_key);
    free(temporary_path);
    free_historical_files(files);
    vr_json_document_free(proof);
    free(claim.proof_json);
    return okay;
}

bool vr_historical_p2_render_tick(vr_db_pool *database, const char *storage_root,
                                  const char *ffmpeg_binary, const char *ffprobe_binary,
                                  bool *processed, vr_error *error) {
    return render_tick(database, storage_root, ffmpeg_binary, ffprobe_binary, NULL, processed, error);
}

bool vr_historical_p2_render_tick_resident(vr_db_pool *database, const char *storage_root,
                                           const char *ffmpeg_binary, const char *ffprobe_binary,
                                           const volatile sig_atomic_t *stop,
                                           bool *processed, vr_error *error) {
    return render_tick(database, storage_root, ffmpeg_binary, ffprobe_binary, stop, processed, error);
}
