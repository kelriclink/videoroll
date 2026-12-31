#define _POSIX_C_SOURCE 200809L

#include "videoroll/render_management.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "render_receipt.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char empty_claim[] =
    "{\"execution\":null,\"render_spec\":null,\"retry_after_seconds\":5}";

static void hex_bytes(const unsigned char *bytes, size_t count, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0U; i < count; ++i) {
        out[i * 2U] = digits[bytes[i] >> 4U];
        out[i * 2U + 1U] = digits[bytes[i] & 15U];
    }
    out[count * 2U] = '\0';
}

static bool make_fence(char fence[65]) {
    unsigned char bytes[32];
    bool okay = vr_crypto_random_bytes(bytes, sizeof(bytes));
    if (okay) {
        bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
        bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
        bytes[22] = (unsigned char)((bytes[22] & 0x0fU) | 0x40U);
        bytes[24] = (unsigned char)((bytes[24] & 0x3fU) | 0x80U);
        hex_bytes(bytes, sizeof(bytes), fence);
    }
    vr_crypto_clear(bytes, sizeof(bytes));
    return okay;
}

static bool copy_column(const vr_db_result *row, size_t column,
                        char **output, size_t *length, vr_error *error) {
    const char *raw;
    char *copy;
    if (row == NULL || vr_db_result_rows(row) != 1U ||
        vr_db_result_is_null(row, 0U, column)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "render claim specification is incomplete");
        return false;
    }
    raw = vr_db_result_value(row, 0U, column, length);
    if (raw == NULL || *length > 4U * 1024U * 1024U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "render claim specification exceeds the limit");
        return false;
    }
    copy = malloc(*length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy render claim specification");
        return false;
    }
    memcpy(copy, raw, *length);
    copy[*length] = '\0';
    *output = copy;
    return true;
}

static bool uuid_text(const char *value, size_t length) {
    if (value == NULL || length != 36U) return false;
    for (size_t i = 0U; i < length; ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (value[i] != '-') return false;
        } else if (!isxdigit((unsigned char)value[i])) {
            return false;
        }
    }
    return true;
}

static bool pinned_spec_valid(const vr_json_document *spec, const char *job_id,
                              size_t job_id_length) {
    const char *value;
    size_t length;
    uint64_t version, size_bytes;
    size_t artifact_count;
    vr_json_value root = vr_json_root_value(spec);
    vr_json_value request = vr_json_object_get_value(spec, root, "request");
    vr_json_value artifacts = vr_json_object_get_value(spec, root, "artifacts");
    if (!vr_json_root_is_object(spec) ||
        !vr_json_object_u64(spec, "schema_version", &version) || version > UINT32_MAX ||
        !vr_json_object_string(spec, "render_job_id", &value, &length) ||
        length != job_id_length || memcmp(value, job_id, length) != 0 ||
        !vr_json_object_string(spec, "task_id", &value, &length) ||
        !uuid_text(value, length) ||
        !vr_json_object_string(spec, "mode", &value, &length) ||
        length != sizeof("dub_burn_in") - 1U ||
        memcmp(value, "dub_burn_in", sizeof("dub_burn_in") - 1U) != 0 ||
        !vr_json_value_is_object(spec, request) ||
        !vr_json_value_is_array(spec, artifacts) ||
        !vr_json_object_array_size(spec, "artifacts", &artifact_count)) return false;
    for (size_t i = 0U; i < artifact_count; ++i) {
        const char *artifact_text;
        size_t artifact_text_length;
        vr_json_value item = vr_json_array_get_value(spec, artifacts, i);
        vr_json_value role = vr_json_object_get_value(spec, item, "role");
        vr_json_value key = vr_json_object_get_value(spec, item, "storage_key");
        vr_json_value url = vr_json_object_get_value(spec, item, "download_url");
        vr_json_value size = vr_json_object_get_value(spec, item, "size_bytes");
        vr_json_value sha = vr_json_object_get_value(spec, item, "sha256");
        if (!vr_json_value_is_object(spec, item) ||
            !vr_json_value_is_string(spec, role, &artifact_text, &artifact_text_length) ||
            !vr_json_value_is_string(spec, key, &artifact_text, &artifact_text_length) ||
            !vr_json_value_is_string(spec, url, &artifact_text, &artifact_text_length) ||
            (size != NULL && !vr_json_value_is_null(spec, size) &&
             !vr_json_value_u64(spec, size, &size_bytes)) ||
            (sha != NULL && !vr_json_value_is_null(spec, sha) &&
             !vr_json_value_is_string(spec, sha, &artifact_text, &artifact_text_length)))
            return false;
    }
    return true;
}

static bool optional_string(const vr_json_document *document, vr_json_value value) {
    const char *text;
    size_t length;
    return value == NULL || vr_json_value_is_null(document, value) ||
        vr_json_value_is_string(document, value, &text, &length);
}

static bool optional_unsigned(const vr_json_document *document, vr_json_value value,
                              uint64_t maximum) {
    uint64_t number;
    return value == NULL || vr_json_value_is_null(document, value) ||
        (vr_json_value_u64(document, value, &number) && number <= maximum);
}

static bool normal_spec_valid(const vr_json_document *spec) {
    bool flag;
    const char *text;
    size_t length;
    uint64_t version;
    vr_json_value root = vr_json_root_value(spec);
    vr_json_value request = vr_json_object_get_value(spec, root, "request");
    vr_json_value render = vr_json_object_get_value(spec, request, "render");
    if (!vr_json_root_is_object(spec) ||
        !vr_json_object_u64(spec, "schema_version", &version) || version > UINT32_MAX ||
        !vr_json_object_string(spec, "render_job_id", &text, &length) ||
        !uuid_text(text, length) ||
        !vr_json_object_string(spec, "task_id", &text, &length) ||
        !uuid_text(text, length) ||
        !vr_json_object_string(spec, "mode", &text, &length) ||
        !((length == 4U && memcmp(text, "noop", 4U) == 0) ||
          (length == 7U && memcmp(text, "burn_in", 7U) == 0) ||
          (length == 8U && memcmp(text, "soft_sub", 8U) == 0)) ||
        !vr_json_value_is_object(spec, request) ||
        !vr_json_value_is_object(spec, render)) return false;
    const char *const bool_keys[] = {"burn_in", "soft_sub", "use_intel_gpu"};
    for (size_t i = 0U; i < sizeof(bool_keys) / sizeof(bool_keys[0]); ++i) {
        vr_json_value value = vr_json_object_get_value(spec, render, bool_keys[i]);
        if (!vr_json_value_is_bool(spec, value, &flag)) return false;
    }
    const char *const string_keys[] = {"video_codec", "ass_style"};
    for (size_t i = 0U; i < sizeof(string_keys) / sizeof(string_keys[0]); ++i) {
        vr_json_value value = vr_json_object_get_value(spec, render, string_keys[i]);
        if (!vr_json_value_is_string(spec, value, &text, &length)) return false;
    }
    return optional_unsigned(spec,
                vr_json_object_get_value(spec, render, "video_crf"), UINT8_MAX) &&
        optional_unsigned(spec,
                vr_json_object_get_value(spec, render, "bitrate_kbps"), UINT32_MAX) &&
        optional_string(spec,
                vr_json_object_get_value(spec, render, "video_preset")) &&
        optional_string(spec,
                vr_json_object_get_value(spec, render, "rate_control"));
}

static bool has_control(const char *value, size_t length) {
    for (size_t i = 0U; i < length; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x20U || c == 0x7fU) return true;
        if (c == 0xc2U && i + 1U < length &&
            (unsigned char)value[i + 1U] >= 0x80U &&
            (unsigned char)value[i + 1U] <= 0x9fU) return true;
    }
    return false;
}

static bool claim_request_shape(const vr_json_document *request) {
    uint64_t slots;
    size_t count;
    const char *value;
    size_t length;
    if (!vr_json_object_u64(request, "available_slots", &slots) ||
        !vr_json_object_array_size(request, "accepted_transfer_modes", &count)) return false;
    for (size_t i = 0U; i < count; ++i) {
        if (!vr_json_object_array_string(request, "accepted_transfer_modes", i,
                                         &value, &length)) return false;
    }
    if (!vr_json_object_array_size(request, "available_encoders", &count)) return false;
    for (size_t i = 0U; i < count; ++i) {
        if (!vr_json_object_array_string(request, "available_encoders", i,
                                         &value, &length)) return false;
    }
    (void)slots;
    (void)length;
    return true;
}

static int check_request(const vr_json_document *request) {
    uint64_t slots;
    size_t count;
    const char *value;
    size_t length;
    bool http = false;
    if (!vr_json_object_u64(request, "available_slots", &slots) ||
        !vr_json_object_array_size(request, "accepted_transfer_modes", &count)) return 422;
    for (size_t i = 0U; i < count; ++i) {
        if (!vr_json_object_array_string(request, "accepted_transfer_modes", i, &value, &length))
            return 422;
        if (length == 4U && memcmp(value, "http", 4U) == 0) http = true;
    }
    if (!vr_json_object_array_size(request, "available_encoders", &count)) return 422;
    if (count > 128U) return 422;
    for (size_t i = 0U; i < count; ++i) {
        if (!vr_json_object_array_string(request, "available_encoders", i, &value, &length))
            return 422;
        if (length > 80U || has_control(value, length)) return 422;
    }
    return slots == 0U || !http ? 204 : 200;
}

static bool artifact_render_spec_valid(const vr_json_document *spec) {
    const char *text;
    size_t length;
    uint64_t schema_version;
    size_t artifact_count;
    vr_json_value root = vr_json_root_value(spec);
    vr_json_value request = vr_json_object_get_value(spec, root, "request");
    vr_json_value artifacts = vr_json_object_get_value(spec, root, "artifacts");
    if (!vr_json_root_is_object(spec) ||
        !vr_json_object_u64(spec, "schema_version", &schema_version) ||
        schema_version > UINT32_MAX ||
        !vr_json_object_string(spec, "render_job_id", &text, &length) ||
        !uuid_text(text, length) ||
        !vr_json_object_string(spec, "task_id", &text, &length) ||
        !uuid_text(text, length) ||
        !vr_json_object_string(spec, "mode", &text, &length) ||
        request == NULL || !vr_json_value_is_array(spec, artifacts) ||
        !vr_json_object_array_size(spec, "artifacts", &artifact_count)) {
        return false;
    }
    for (size_t index = 0U; index < artifact_count; ++index) {
        vr_json_value item = vr_json_array_get_value(spec, artifacts, index);
        vr_json_value role = vr_json_object_get_value(spec, item, "role");
        vr_json_value key = vr_json_object_get_value(spec, item, "storage_key");
        vr_json_value size = vr_json_object_get_value(spec, item, "size_bytes");
        vr_json_value sha = vr_json_object_get_value(spec, item, "sha256");
        vr_json_value url = vr_json_object_get_value(spec, item, "download_url");
        uint64_t ignored_size;
        if (!vr_json_value_is_object(spec, item) ||
            !vr_json_value_is_string(spec, role, &text, &length) ||
            !vr_json_value_is_string(spec, key, &text, &length) ||
            !vr_json_value_is_string(spec, url, &text, &length) ||
            (size != NULL && !vr_json_value_is_null(spec, size) &&
             !vr_json_value_u64(spec, size, &ignored_size)) ||
            (sha != NULL && !vr_json_value_is_null(spec, sha) &&
             !vr_json_value_is_string(spec, sha, &text, &length))) {
            return false;
        }
    }
    return true;
}

int vr_worker_artifact_open(vr_db_pool *db, const char *storage_root,
                            const char *authorization, const char *execution_id,
                            const char *role, size_t role_length,
                            int *descriptor, uint64_t *file_size,
                            const char **detail) {
    static const char execution_query[] =
        "SELECT e.state,COALESCE(e.lease_until>clock_timestamp(),false),e.render_spec::text "
        "FROM vr2_render_executions e JOIN vr2_render_workers w ON w.id=e.worker_id "
        "WHERE e.id=$1::uuid AND w.credential_hash=$2 AND w.enabled=true";
    vr_db_result *row = NULL;
    vr_json_document *spec = NULL;
    vr_error error;
    unsigned char digest[32] = {0};
    char auth_hash[65] = {0};
    const char *token;
    const char *state;
    const char *lease_active;
    const char *spec_json;
    size_t spec_length = 0U;
    char *storage_key = NULL;
    uint64_t opened_size = 0U;
    int opened_descriptor = -1;
    int status = 500;

    if (descriptor != NULL) *descriptor = -1;
    if (file_size != NULL) *file_size = 0U;
    if (detail != NULL) *detail = "internal server error";
    if (db == NULL || storage_root == NULL || authorization == NULL ||
        execution_id == NULL || role == NULL || descriptor == NULL ||
        file_size == NULL || detail == NULL) {
        return 500;
    }
    if (strncmp(authorization, "Bearer ", 7U) != 0) {
        *detail = "not authorized";
        return 401;
    }
    token = authorization + 7U;
    if (strlen(token) != 64U) {
        *detail = "not authorized";
        return 401;
    }
    for (size_t index = 0U; index < 64U; ++index) {
        if (!isxdigit((unsigned char)token[index])) {
            *detail = "not authorized";
            return 401;
        }
    }
    if (!vr_crypto_sha256((const unsigned char *)token, 64U, digest)) goto done;
    hex_bytes(digest, sizeof(digest), auth_hash);
    vr_crypto_clear(digest, sizeof(digest));
    vr_error_clear(&error);
    if (!vr_db_query_params(db, execution_query, 2,
            (const char *const[]){execution_id, auth_hash}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 401;
        *detail = "not authorized";
        goto done;
    }
    state = vr_db_result_value(row, 0U, 0U, NULL);
    lease_active = vr_db_result_value(row, 0U, 1U, NULL);
    if (state == NULL || lease_active == NULL) goto done;
    if ((strcmp(state, "running") != 0 && strcmp(state, "uploading") != 0) ||
        strcmp(lease_active, "t") != 0) {
        status = 409;
        *detail = "conflict: render lease expired";
        goto done;
    }
    if (vr_db_result_is_null(row, 0U, 2U)) {
        status = 409;
        *detail = "conflict: remote render spec has not been committed";
        goto done;
    }
    spec_json = vr_db_result_value(row, 0U, 2U, &spec_length);
    if (spec_json == NULL || spec_length > 4U * 1024U * 1024U ||
        !vr_json_parse(spec_json, spec_length, 4U * 1024U * 1024U,
                       &spec, &error) || !artifact_render_spec_valid(spec)) {
        status = 409;
        *detail = "conflict: remote render spec has not been committed";
        goto done;
    }
    size_t artifact_count = 0U;
    vr_json_value root = vr_json_root_value(spec);
    vr_json_value artifacts = vr_json_object_get_value(spec, root, "artifacts");
    if (!vr_json_object_array_size(spec, "artifacts", &artifact_count)) {
        status = 409;
        *detail = "conflict: remote render spec has not been committed";
        goto done;
    }
    for (size_t index = 0U; index < artifact_count; ++index) {
        vr_json_value item = vr_json_array_get_value(spec, artifacts, index);
        vr_json_value artifact_role = vr_json_object_get_value(spec, item, "role");
        vr_json_value key_value = vr_json_object_get_value(spec, item, "storage_key");
        const char *candidate_role;
        const char *candidate_key;
        size_t candidate_role_length = 0U;
        size_t candidate_key_length = 0U;
        if (!vr_json_value_is_string(spec, artifact_role,
                                     &candidate_role, &candidate_role_length) ||
            !vr_json_value_is_string(spec, key_value,
                                     &candidate_key, &candidate_key_length)) {
            status = 409;
            *detail = "conflict: remote render spec has not been committed";
            goto done;
        }
        if (candidate_role_length != role_length ||
            memcmp(candidate_role, role, role_length) != 0) continue;
        if (candidate_key_length == SIZE_MAX) goto done;
        storage_key = malloc(candidate_key_length + 1U);
        if (storage_key == NULL) goto done;
        memcpy(storage_key, candidate_key, candidate_key_length);
        storage_key[candidate_key_length] = '\0';
        break;
    }
    if (storage_key == NULL) {
        status = 404;
        *detail = "resource not found: render artifact role missing";
        goto done;
    }
    vr_json_document_free(spec);
    spec = NULL;
    vr_db_result_free(row);
    row = NULL;
    opened_descriptor = vr_storage_open_file(storage_root, storage_key,
                                              &opened_size, &error);
    if (opened_descriptor < 0) {
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            status = 400;
            *detail = strcmp(error.message, "symbolic link in storage path") == 0
                ? "invalid input: symbolic link in storage path"
                : "invalid input: invalid storage key";
        }
        goto done;
    }
    if (opened_size == 0U) {
        status = 404;
        *detail = "resource not found: render input file is empty";
        goto done;
    }
    *descriptor = opened_descriptor;
    opened_descriptor = -1;
    *file_size = opened_size;
    *detail = NULL;
    status = 200;
done:
    if (opened_descriptor >= 0) (void)close(opened_descriptor);
    vr_db_result_free(row);
    vr_json_document_free(spec);
    free(storage_key);
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(auth_hash, sizeof(auth_hash));
    return status;
}

static void output_probe_set_detail(char *detail, size_t capacity,
                                    const char *message) {
    if (detail != NULL && capacity > 0U) {
        (void)snprintf(detail, capacity, "%s", message);
    }
}

static bool output_probe_fence_matches(const char *saved, size_t saved_length,
                                       const char *received) {
    const size_t received_length = received == NULL ? 0U : strlen(received);
    return saved_length > 0U && saved_length == received_length &&
        vr_crypto_constant_time_equal((const unsigned char *)saved,
                                      (const unsigned char *)received,
                                      saved_length);
}

int vr_worker_output_probe(vr_db_pool *db, const char *authorization,
                           const char *execution_id, const char *fence_token,
                           char **response, size_t *response_length,
                           char *detail, size_t detail_capacity) {
    static const char native_query[] =
        "SELECT e.fence_token,e.uploaded_asset_id::text,"
        "CASE WHEN a.id IS NULL THEN NULL ELSE jsonb_build_object('id',a.id,"
        "'task_id',a.task_id,'kind',a.kind::text,'storage_key',a.storage_key,"
        "'sha256',a.sha256,'size_bytes',a.size_bytes,'duration_ms',a.duration_ms,"
        "'created_at',a.created_at)::text END FROM vr2_render_workers w "
        "JOIN vr2_render_executions e ON e.worker_id=w.id "
        "LEFT JOIN assets a ON a.id=e.uploaded_asset_id "
        "WHERE w.credential_hash=$1 AND w.enabled=true AND e.id=$2::uuid";
    static const char legacy_worker_query[] =
        "SELECT id::text FROM render_workers WHERE credential_hash=$1 "
        "AND runtime_engine='python' AND credential_revoked_at IS NULL AND enabled=true";
    static const char legacy_execution_query[] =
        "SELECT worker_id::text,fence_token,state,"
        "output_json->>'uploaded_output_asset_id' FROM render_executions "
        "WHERE id=$1::uuid";
    static const char legacy_asset_query[] =
        "SELECT jsonb_build_object('id',id,'kind',kind::text,'storage_key',storage_key,"
        "'sha256',sha256,'size_bytes',size_bytes,'duration_ms',duration_ms,"
        "'created_at',created_at)::text FROM assets WHERE id=$1::uuid";
    vr_db_result *row = NULL;
    vr_error error;
    unsigned char digest[32] = {0};
    char auth_hash[65] = {0};
    const char *token;
    const char *saved_fence;
    const char *asset_id;
    size_t token_length;
    size_t saved_fence_length = 0U;
    size_t asset_id_length = 0U;
    bool legacy = false;
    int status = 500;

    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    output_probe_set_detail(detail, detail_capacity, "internal server error");
    if (db == NULL || authorization == NULL || execution_id == NULL ||
        fence_token == NULL || response == NULL || response_length == NULL ||
        detail == NULL || detail_capacity == 0U) return 500;
    if (strncasecmp(authorization, "Bearer ", 7U) != 0) {
        output_probe_set_detail(detail, detail_capacity, "not authorized");
        return 401;
    }
    token = authorization + 7U;
    token_length = strlen(token);
    if (token_length >= 16U && token_length <= 256U &&
        strncmp(token, "vrw_", 4U) == 0) {
        legacy = true;
    } else if (strncmp(authorization, "Bearer ", 7U) == 0 && token_length == 64U) {
        bool hexadecimal = true;
        for (size_t index = 0U; index < token_length; ++index) {
            if (!isxdigit((unsigned char)token[index])) hexadecimal = false;
        }
        if (!hexadecimal) {
            output_probe_set_detail(detail, detail_capacity, "not authorized");
            return 401;
        }
    } else {
        output_probe_set_detail(detail, detail_capacity, "not authorized");
        return 401;
    }
    if (!vr_crypto_sha256((const unsigned char *)token, token_length, digest)) goto done;
    hex_bytes(digest, sizeof(digest), auth_hash);
    vr_crypto_clear(digest, sizeof(digest));
    vr_error_clear(&error);

    if (!legacy) {
        if (!vr_db_query_params(db, native_query, 2,
                (const char *const[]){auth_hash, execution_id}, &row, &error)) goto done;
        if (vr_db_result_rows(row) != 1U) {
            status = 401;
            output_probe_set_detail(detail, detail_capacity, "not authorized");
            goto done;
        }
        if (vr_db_result_is_null(row, 0U, 0U)) {
            saved_fence = "";
        } else {
            saved_fence = vr_db_result_value(row, 0U, 0U, &saved_fence_length);
        }
        if (saved_fence == NULL ||
            !output_probe_fence_matches(saved_fence, saved_fence_length, fence_token)) {
            status = 409;
            output_probe_set_detail(detail, detail_capacity,
                                    "conflict: render execution fenced");
            goto done;
        }
        if (vr_db_result_is_null(row, 0U, 1U)) {
            status = 404;
            output_probe_set_detail(detail, detail_capacity,
                                    "resource not found: execution output not yet uploaded");
            goto done;
        }
        if (vr_db_result_is_null(row, 0U, 2U)) {
            status = 404;
            output_probe_set_detail(detail, detail_capacity,
                                    "resource not found: asset not found");
            goto done;
        }
        if (!copy_column(row, 2U, response, response_length, &error)) goto done;
        status = 200;
        detail[0] = '\0';
        goto done;
    }

    if (!vr_db_query_params(db, legacy_worker_query, 1,
            (const char *const[]){auth_hash}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 401;
        output_probe_set_detail(detail, detail_capacity, "not authorized");
        goto done;
    }
    size_t worker_id_length = 0U;
    const char *worker_id = vr_db_result_value(row, 0U, 0U, &worker_id_length);
    char worker_id_copy[37];
    if (!uuid_text(worker_id, worker_id_length)) goto done;
    memcpy(worker_id_copy, worker_id, sizeof(worker_id_copy) - 1U);
    worker_id_copy[36] = '\0';
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_query_params(db, legacy_execution_query, 1,
            (const char *const[]){execution_id}, &row, &error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        status = 404;
        output_probe_set_detail(detail, detail_capacity,
                                "resource not found: render execution not found");
        goto done;
    }
    size_t assigned_worker_length = 0U;
    const char *assigned_worker = vr_db_result_value(row, 0U, 0U,
                                                     &assigned_worker_length);
    if (assigned_worker == NULL || assigned_worker_length != sizeof(worker_id_copy) - 1U)
        goto done;
    if (memcmp(assigned_worker, worker_id_copy, sizeof(worker_id_copy) - 1U) != 0) {
        status = 401;
        output_probe_set_detail(detail, detail_capacity, "not authorized");
        goto done;
    }
    if (vr_db_result_is_null(row, 0U, 1U)) goto done;
    saved_fence = vr_db_result_value(row, 0U, 1U, &saved_fence_length);
    if (saved_fence == NULL) goto done;
    token_length = strlen(fence_token);
    if (token_length < 16U || token_length > 64U) {
        status = 400;
        output_probe_set_detail(detail, detail_capacity,
                                "invalid input: invalid render execution fence token");
        goto done;
    }
    if (!output_probe_fence_matches(saved_fence, saved_fence_length, fence_token)) {
        status = 409;
        output_probe_set_detail(detail, detail_capacity,
                                "conflict: stale render execution fence token");
        goto done;
    }
    const char *state = vr_db_result_value(row, 0U, 2U, NULL);
    if (state == NULL) goto done;
    if (strcmp(state, "claimed") != 0 && strcmp(state, "running") != 0 &&
        strcmp(state, "uploading") != 0) {
        status = 409;
        (void)snprintf(detail, detail_capacity,
                       "conflict: render execution is %.48s", state);
        goto done;
    }
    if (vr_db_result_is_null(row, 0U, 3U)) {
        status = 404;
        output_probe_set_detail(detail, detail_capacity,
                                "resource not found: render output not registered");
        goto done;
    }
    asset_id = vr_db_result_value(row, 0U, 3U, &asset_id_length);
    if (!uuid_text(asset_id, asset_id_length)) {
        status = 404;
        output_probe_set_detail(detail, detail_capacity,
                                "resource not found: render output not registered");
        goto done;
    }
    char asset_id_copy[37];
    memcpy(asset_id_copy, asset_id, 36U);
    asset_id_copy[36] = '\0';
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_query_params(db, legacy_asset_query, 1,
            (const char *const[]){asset_id_copy}, &row, &error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        status = 404;
        output_probe_set_detail(detail, detail_capacity,
                                "resource not found: render output asset missing");
        goto done;
    }
    if (!copy_column(row, 0U, response, response_length, &error)) goto done;
    status = 200;
    detail[0] = '\0';
done:
    vr_db_result_free(row);
    if (status != 200) {
        free(*response);
        *response = NULL;
        *response_length = 0U;
    }
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(auth_hash, sizeof(auth_hash));
    return status;
}

static bool response_json(vr_db_transaction *tx, const char *execution_id,
                          const char *worker_id, const char *fence,
                          char **response, size_t *response_length, vr_error *error) {
    static const char query[] =
        "SELECT jsonb_build_object('execution',jsonb_build_object('id',id,'worker_id',worker_id,"
        "'render_job_id',job_id,'attempt',attempt,'fence_token',fence_token,'state',state,"
        "'progress',progress,'transfer_mode','http','lease_until',lease_until,"
        "'render_spec',render_spec),'render_spec',render_spec,'retry_after_seconds',5)::text "
        "FROM vr2_render_executions WHERE id=$1::uuid AND worker_id=$2::uuid "
        "AND fence_token=$3 AND state='running' AND lease_until>clock_timestamp()";
    vr_db_result *row = NULL;
    bool okay = false;
    if (!vr_db_transaction_query(tx, query, 3,
            (const char *const[]){execution_id, worker_id, fence}, &row, error)) goto done;
    okay = copy_column(row, 0U, response, response_length, error);
done:
    vr_db_result_free(row);
    return okay;
}

/* A spec snapshot contains one row per required digest (or a single row
 * with NULL proof fields). Keep the DB result, not a connection or any
 * scheduler lock, while validating the files. */
enum { SPEC_JSON, SPEC_MODE, SPEC_JOB, PROOF_KEY, PROOF_SHA, PROOF_SIZE, PROOF_ID, SPEC_COLS };

static bool same_result(const vr_db_result *a, const vr_db_result *b, size_t columns) {
    if (vr_db_result_rows(a) != vr_db_result_rows(b)) return false;
    for (size_t i = 0; i < vr_db_result_rows(a); ++i) {
        for (size_t j = 0; j < columns; ++j) {
            const char *x = vr_db_result_value(a, i, j, NULL);
            const char *y = vr_db_result_value(b, i, j, NULL);
            if (x != y && (!x || !y || strcmp(x, y))) return false;
        }
    }
    return true;
}

/* Missing/invalid input consumes a bounded preparation attempt. A genuine
 * I/O failure (including EMFILE) must not consume a remote attempt. */
static int inspect_file(const char *root, const char *key, bool hash,
                        uint64_t *size, char digest[65], vr_error *error) {
    int fd = vr_storage_open_file(root, key, size, error);
    if (fd < 0) return error->code == VR_ERROR_NOT_FOUND || error->code == VR_ERROR_INVALID_ARGUMENT ||
                       (error->code == VR_ERROR_INTERNAL && !error->system_errno) ? 409 : 500;
    int code = 200;
    if (hash) {
        struct stat before, after;
        uint64_t hashed;
        if (fstat(fd, &before) || !vr_storage_fd_sha256(fd, digest, &hashed, error)) {
            code = 500;
        } else {
            /* Catch replacement or in-place edits during a long read. */
            uint64_t current;
            int check = vr_storage_open_file(root, key, &current, error);
            if (check < 0 || fstat(check, &after) || current != *size || hashed != *size ||
                before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
                before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
                before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) code = 500;
            if (check >= 0) (void)close(check);
        }
    }
    (void)close(fd);
    return code;
}

static int prepare_spec(const vr_db_result *snapshot, const char *root, bool p2,
                        char **prepared, vr_error *error) {
    size_t length = 0;
    const char *raw = vr_db_result_value(snapshot, 0, SPEC_JSON, &length);
    vr_json_document *doc = NULL;
    int code = 409;
    if (!raw || !vr_json_parse(raw, length, 4U * 1024U * 1024U, &doc, error))
        return error->code == VR_ERROR_OUT_OF_MEMORY ? 500 : 409;
    if (p2) {
        const char *job = vr_db_result_value(snapshot, 0, SPEC_JOB, &length);
        if (uuid_text(job, length) && pinned_spec_valid(doc, job, length)) code = 200;
        goto done;
    }
    size_t count;
    if (!normal_spec_valid(doc) || !vr_json_object_array_size(doc, "artifacts", &count) ||
        count == 0 || count > 3) goto done;
    for (size_t i = 0; i < vr_db_result_rows(snapshot); ++i) {
        const char *key = vr_db_result_value(snapshot, i, PROOF_KEY, NULL);
        if (!key) continue;
        const char *sha = vr_db_result_value(snapshot, i, PROOF_SHA, NULL);
        const char *size = vr_db_result_value(snapshot, i, PROOF_SIZE, NULL);
        if (!sha || strlen(sha) != 64 || !size) goto done;
        char *end, actual[65];
        errno = 0;
        unsigned long long expected = strtoull(size, &end, 10);
        if (errno || *end || !expected || expected > INT64_MAX) goto done;
        uint64_t bytes;
        int rc = inspect_file(root, key, true, &bytes, actual, error);
        if (rc != 200) { code = rc; goto done; }
        if (bytes != expected || strcmp(sha, actual)) goto done;
    }
    vr_json_value artifacts = vr_json_object_get_value(doc, vr_json_root_value(doc), "artifacts");
    uint64_t sizes[3];
    char hashes[3][65];
    for (size_t i = 0; i < count; ++i) {
        vr_json_value artifact = vr_json_array_get_value(doc, artifacts, i);
        const char *key, *sha;
        size_t n;
        if (!vr_json_value_is_string(doc, vr_json_object_get_value(doc, artifact, "storage_key"),
                                     &key, &n) || memchr(key, '\0', n)) goto done;
        bool saved = vr_json_value_is_string(doc, vr_json_object_get_value(doc, artifact, "sha256"),
                                             &sha, &n) && n == 64;
        int rc = inspect_file(root, key, !saved, &sizes[i], hashes[i], error);
        if (rc != 200) { code = rc; goto done; }
        if (sizes[i] > INT64_MAX) goto done;
        if (saved) memcpy(hashes[i], sha, 64);
    }
    for (size_t i = 0; i < count; ++i) {
        if (!vr_json_object_array_object_set_i64(doc, "artifacts", i, "size_bytes", (int64_t)sizes[i], error) ||
            !vr_json_object_array_object_set_string(doc, "artifacts", i, "sha256", hashes[i], 64, error)) {
            code = 500; goto done;
        }
    }
    code = vr_json_write(doc, prepared, &length, error) ? 200 : 500;
done:
    vr_json_document_free(doc);
    return code;
}

/* Avoid filling the local executor with redundant reads of a single slow
 * video. This short list only hints which IDs to skip; the DB recheck is
 * authoritative even when another API process inspects the same row. */
struct inspection {
    vr_db_pool *db;
    const char *id;
    struct inspection *next;
};
static pthread_mutex_t inspections_lock = PTHREAD_MUTEX_INITIALIZER;
static struct inspection *inspections;

static bool start_inspection(struct inspection *item) {
    pthread_mutex_lock(&inspections_lock);
    for (struct inspection *p = inspections; p; p = p->next) {
        if (p->db == item->db && !strcmp(p->id, item->id)) {
            pthread_mutex_unlock(&inspections_lock);
            return false;
        }
    }
    item->next = inspections;
    inspections = item;
    pthread_mutex_unlock(&inspections_lock);
    return true;
}

static void end_inspection(struct inspection *item) {
    pthread_mutex_lock(&inspections_lock);
    struct inspection **p = &inspections;
    while (*p && *p != item) p = &(*p)->next;
    if (*p) *p = item->next;
    pthread_mutex_unlock(&inspections_lock);
}

static void skip_candidate(char *skip, size_t capacity, const vr_db_result *candidate) {
    const char *id = vr_db_result_value(candidate, 0, 0, NULL);
    size_t offset = strlen(skip) - 1;
    snprintf(skip + offset, capacity - offset, "%s%s}", offset == 1 ? "" : ",", id);
}

/* Both passes use receipt admission, including the explicit parallel and
 * post-publication P2 exceptions. Lock task -> workflow -> job -> execution,
 * then take a fresh statement snapshot before returning a writable candidate.
 * 206 means contention/drift: skip this ID without charging an attempt. */
static int pick(vr_db_pool *db, vr_db_transaction **tx, const char *worker_id,
                const char *auth_hash, const vr_json_document *request,
                const char *skip, vr_db_result **selection, vr_error *error) {
    static const char lock_query[] =
        "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))";
    static const char worker_query[] =
        "SELECT draining,status,COALESCE(last_seen_at<now()-interval '5 minutes',true),"
        "max_concurrency,COALESCE(capabilities->'dub_burn_in'='true'::jsonb,false) "
        "FROM vr2_render_workers WHERE id=$1::uuid AND enabled AND credential_hash=$2 "
        "AND runtime_engine='rust-v2' FOR UPDATE";
    static const char picker[] =
        "SELECT r.id::text,r.mode,r.xmin::text,r.task_id::text,r.workflow_id::text,r.job_id::text "
        "FROM render_executions r "
        "JOIN vr2_jobs j ON j.id=r.job_id JOIN pipeline_runs w ON w.id=r.workflow_id "
        "JOIN tasks t ON t.id=r.task_id WHERE w.engine='rust-v2' AND j.state='awaiting' "
        "AND j.external_ticket=r.id::text AND j.task_id=r.task_id "
        "AND j.workflow_id=r.workflow_id AND w.task_id=r.task_id "
        VR_RENDER_CURRENT_PARENT
        "AND r.runtime_engine='rust-v2' AND r.id<>ALL($2::uuid[]) "
        "AND ($3::uuid IS NULL OR r.id=$3::uuid) "
        "AND r.attempt<5 AND r.uploaded_asset_id IS NULL "
        "AND ((r.state='queued' AND (r.lease_until IS NULL OR r.lease_until<now())) "
        "OR (r.state IN ('running','uploading') AND r.lease_until<now())) "
        "AND ((j.stage='render' AND r.mode<>'dub_burn_in') "
        "OR (j.stage='dubbing' AND r.mode='dub_burn_in' AND $1::bool)) "
        "ORDER BY t.priority DESC,r.created_at,r.id LIMIT 1";
    static const char *const parent_locks[] = {
        "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE SKIP LOCKED",
        "SELECT id FROM pipeline_runs WHERE id=$1::uuid FOR UPDATE SKIP LOCKED",
        "SELECT id FROM operation_inbox WHERE id=$1::uuid FOR UPDATE SKIP LOCKED",
        "SELECT id FROM render_executions WHERE id=$1::uuid FOR UPDATE SKIP LOCKED"
    };
    static const size_t lock_columns[] = {3, 4, 5, 0};
    vr_db_result *row = NULL;
    int code = 500;
    if (!vr_db_transaction_begin(db, tx, error) ||
        !vr_db_transaction_query(*tx, lock_query, 0, NULL, &row, error)) goto done;
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(*tx, worker_query, 2,
            (const char *const[]){worker_id, auth_hash}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) { code = 401; goto done; }
    bool draining = strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0;
    const char *status = vr_db_result_value(row, 0U, 1U, NULL);
    bool stale = strcmp(vr_db_result_value(row, 0U, 2U, NULL), "t") == 0;
    int max_concurrency = atoi(vr_db_result_value(row, 0U, 3U, NULL));
    bool dub_capability = strcmp(vr_db_result_value(row, 0U, 4U, NULL), "t") == 0;
    int validation = check_request(request);
    if (validation == 204) { code = 204; goto done; }
    if (validation != 200) { code = validation; goto done; }
    if (draining || stale || strcmp(status, "paused") == 0 || strcmp(status, "draining") == 0)
        { code = 204; goto done; }
    vr_db_result_free(row); row = NULL;
    if (!vr_db_transaction_query(*tx,
            "SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings "
            "WHERE key='workflow.global_pause'),false),"
            "(SELECT count(*) FROM vr2_render_executions WHERE worker_id=$1::uuid "
            "AND state IN ('running','uploading','canceled','paused') AND lease_until>now())::text",
            1, (const char *const[]){worker_id}, &row, error)) goto done;
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0 ||
        atoi(vr_db_result_value(row, 0U, 1U, NULL)) >= max_concurrency) { code = 204; goto done; }
    vr_db_result_free(row); row = NULL;
    const char *args[] = {dub_capability ? "true" : "false", skip, NULL};
    if (!vr_db_transaction_query(*tx, picker, 3, args, selection, error)) goto done;
    if (!vr_db_result_rows(*selection)) { code = 204; goto done; }
    for (size_t i = 0; i < sizeof(parent_locks) / sizeof(parent_locks[0]); ++i) {
        const char *id = vr_db_result_value(*selection, 0, lock_columns[i], NULL);
        if (!vr_db_transaction_query(*tx, parent_locks[i], 1, &id, &row, error)) goto done;
        bool locked = vr_db_result_rows(row) == 1;
        vr_db_result_free(row); row = NULL;
        if (!locked) { code = 206; goto done; }
    }
    args[2] = vr_db_result_value(*selection, 0, 0, NULL);
    if (!vr_db_transaction_query(*tx, picker, 3, args, &row, error)) goto done;
    if (!same_result(*selection, row, 6)) { code = 206; goto done; }
    code = 200;
done:
    vr_db_result_free(row);
    return code;
}

int vr_worker_claim(vr_db_pool *db, const char *storage_root,
                    const char *worker_id, const char *authorization,
                    const char *body, size_t body_length, char **response) {
    static const char claim_p2[] =
        "SELECT render_spec::text,mode,job_id::text,NULL,NULL,NULL,NULL "
        "FROM vr2_render_executions WHERE id=$1::uuid";
    static const char claim_normal_prefix[] =
        "WITH c AS (SELECT e.*,w.configuration AS cfg,COALESCE(a.value_json,'{}'::jsonb) AS saved,"
        "COALESCE((w.configuration->'standalone_subtitle_runtime_profile'='true'::jsonb "
        "OR w.configuration->'legacy_auto_runtime_profile'='true'::jsonb),false) AS runtime_profile "
        "FROM vr2_render_executions e JOIN vr2_workflows w ON w.id=e.workflow_id "
        "LEFT JOIN app_settings a ON a.key='subtitle.auto_profile' WHERE e.id=$1::uuid), "
        "p0 AS (SELECT c.*,COALESCE((jsonb_typeof(saved->'video_crf')='number' AND "
        "((saved->>'video_crf') !~ '^-?[0-9]+$' OR (saved->>'video_crf')::numeric < -9223372036854775808 "
        "OR (saved->>'video_crf')::numeric > 9223372036854775807)) OR "
        "(saved ? 'video_crf' AND jsonb_typeof(saved->'video_crf') NOT IN ('number','null')),false) AS runtime_profile_invalid "
        "FROM c), ";
    static const char claim_normal_profile[] =
        "base AS (SELECT p0.*,CASE WHEN runtime_profile AND runtime_profile_invalid THEN "
        "jsonb_build_object('burn_in',true,'soft_sub',false,'video_codec','h264','use_intel_gpu',false,"
        "'video_crf',null,'video_preset',null,'rate_control',null,'bitrate_kbps',null,'ass_style','clean_white') "
        "WHEN runtime_profile THEN jsonb_build_object("
        "'burn_in',CASE WHEN jsonb_typeof(saved->'burn_in')='boolean' THEN saved->'burn_in' WHEN saved ? 'burn_in' THEN 'false'::jsonb ELSE 'true'::jsonb END,"
        "'soft_sub',CASE WHEN jsonb_typeof(saved->'soft_sub')='boolean' THEN saved->'soft_sub' ELSE 'false'::jsonb END,"
        "'video_codec',CASE WHEN jsonb_typeof(saved->'video_codec')='string' AND saved->>'video_codec' IN ('av1','h264') THEN saved->'video_codec' ELSE '\"av1\"'::jsonb END,"
        "'use_intel_gpu',CASE WHEN jsonb_typeof(saved->'use_intel_gpu')='boolean' THEN saved->'use_intel_gpu' ELSE 'false'::jsonb END,"
        "'video_crf',CASE WHEN jsonb_typeof(saved->'video_crf')='number' THEN to_jsonb(GREATEST(0,LEAST(63,(saved->>'video_crf')::numeric))) ELSE 'null'::jsonb END,"
        "'video_preset',CASE WHEN jsonb_typeof(saved->'video_preset')='string' AND COALESCE(CASE WHEN saved->>'video_codec'='h264' "
        "THEN lower(btrim(saved->>'video_preset')) IN ('ultrafast','superfast','veryfast','faster','fast','medium','slow','slower','veryslow','placebo') "
        "ELSE btrim(saved->>'video_preset') ~ '^-?[0-9]+$' END,false) THEN CASE WHEN saved->>'video_codec'='h264' "
        "THEN to_jsonb(lower(btrim(saved->>'video_preset'))) ELSE to_jsonb(GREATEST(0,LEAST(13,(btrim(saved->>'video_preset'))::numeric))::integer::text) END ELSE 'null'::jsonb END,"
        "'rate_control',null,'bitrate_kbps',null,'ass_style','clean_white') "
        "ELSE CASE WHEN jsonb_typeof(saved)='object' THEN saved ELSE '{}'::jsonb END END AS base_profile FROM p0), "
        "p AS (SELECT base.*,CASE WHEN render_spec ? 'native_render_profile' THEN render_spec->'native_render_profile' "
        "WHEN render_spec#>>'{request,native_profile_frozen}'='true' THEN render_spec#>'{request,render}' "
        "ELSE base_profile||(CASE WHEN jsonb_typeof(cfg->'render')='object' THEN cfg->'render' ELSE '{}'::jsonb END) END AS raw "
        "FROM base), prof AS (SELECT p.*,jsonb_build_object('burn_in',COALESCE(raw->'burn_in','true'::jsonb),"
        "'soft_sub',COALESCE(raw->'soft_sub','false'::jsonb),'video_codec',COALESCE(raw->'video_codec','\"h264\"'::jsonb),"
        "'use_intel_gpu',COALESCE(raw->'use_intel_gpu','false'::jsonb),'video_crf',COALESCE(raw->'video_crf','null'::jsonb),"
        "'video_preset',COALESCE(raw->'video_preset','null'::jsonb),'rate_control',COALESCE(raw->'rate_control','null'::jsonb),"
        "'bitrate_kbps',COALESCE(raw->'bitrate_kbps','null'::jsonb),'ass_style',COALESCE(raw->'ass_style','\"clean_white\"'::jsonb)) AS render_profile "
        "FROM p), subtitle AS (SELECT prof.*,s.id AS subtitle_job,s.result AS subtitle_result,"
        "CASE WHEN prof.cfg ? 'after_render_publish' THEN prof.cfg#>>'{after_render_input,key}' "
        "WHEN prof.cfg ? 'subtitle_resume_plan' THEN prof.cfg#>>'{subtitle_resume_plan,video,key}' "
        "ELSE (SELECT storage_key FROM assets WHERE task_id=prof.task_id AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1) END AS source_key,"
        "(SELECT storage_key FROM assets WHERE task_id=prof.task_id AND kind::text='subtitle_ass' ORDER BY created_at DESC,id DESC LIMIT 1) AS latest_ass,"
        "(SELECT storage_key FROM assets WHERE task_id=prof.task_id AND kind::text='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1) AS latest_srt,"
        "(SELECT storage_key FROM assets WHERE task_id=prof.task_id AND kind::text='subtitle_ass' AND storage_key='v2/render/'||prof.task_id::text||'/'||prof.job_id::text||'/subtitle-layout-v2.ass' LIMIT 1) AS prepared_ass,"
        "(SELECT storage_key FROM assets WHERE task_id=prof.task_id AND kind::text='subtitle_ass' AND storage_key='v2/render/'||prof.task_id::text||'/'||prof.job_id::text||'/subtitle.ass' LIMIT 1) AS old_prepared_ass "
        "FROM prof LEFT JOIN LATERAL (SELECT id,result FROM vr2_jobs WHERE task_id=prof.task_id AND workflow_id=prof.workflow_id AND stage='subtitle' AND state='succeeded' LIMIT 1) s ON true), ";
    static const char claim_normal_resume[] =
        "resume AS (SELECT subtitle.*,CASE WHEN NOT (cfg ? 'subtitle_resume_plan') THEN true ELSE COALESCE("
        "jsonb_typeof(cfg->'subtitle_resume_plan')='object' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'original_job')='string' "
        "AND (cfg->'subtitle_resume_plan'->>'original_job') ~* '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'video')='object' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'video'->'key')='string' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'video'->'sha256')='string' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'source')='object' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'source'->'key')='string' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'source'->'sha256')='string' "
        "AND (NOT ((cfg->'subtitle_resume_plan') ? 'final_segments') "
        "OR jsonb_typeof(cfg->'subtitle_resume_plan'->'final_segments')='null' "
        "OR (jsonb_typeof(cfg->'subtitle_resume_plan'->'final_segments')='object' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'final_segments'->'key')='string' "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'final_segments'->'sha256')='string')) "
        "AND jsonb_typeof(cfg->'subtitle_resume_plan'->'original_translated')='boolean' "
        "AND subtitle_result->'subtitle_resume_plan'=cfg->'subtitle_resume_plan',false) END AS resume_plan_valid "
        "FROM subtitle), ";
    static const char claim_normal_keys[] =
        "keys AS (SELECT resume.*,CASE WHEN subtitle_job IS NULL THEN latest_ass WHEN subtitle_result->'no_speech'='true'::jsonb THEN NULL "
        "WHEN subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' "
        "AND subtitle_result->>'ass_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.ass' THEN subtitle_result->>'ass_key' "
        "WHEN subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' THEN NULL ELSE latest_ass END AS current_ass,"
        "CASE WHEN subtitle_job IS NULL THEN latest_srt WHEN subtitle_result->'no_speech'='true'::jsonb THEN NULL "
        "WHEN subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' THEN subtitle_result->>'srt_key' "
        "ELSE latest_srt END AS current_srt,"
        "CASE WHEN cfg ? 'after_render_publish' THEN subtitle_job IS NOT NULL AND ("
        "subtitle_result->'no_speech'='true'::jsonb OR ("
        "subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' "
        "AND (subtitle_result->'ass_key' IS NULL OR subtitle_result->'ass_key'='null'::jsonb OR "
        "subtitle_result->>'ass_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.ass'))) "
        "WHEN cfg ? 'subtitle_resume_plan' THEN resume_plan_valid AND subtitle_job IS NOT NULL "
        "AND subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' "
        "AND (subtitle_result->'ass_key' IS NULL OR subtitle_result->'ass_key'='null'::jsonb OR "
        "subtitle_result->>'ass_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.ass') "
        "ELSE CASE WHEN subtitle_job IS NULL OR subtitle_result->'no_speech'='true'::jsonb OR "
        "subtitle_result->>'srt_key' IS DISTINCT FROM 'v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' THEN true ELSE "
        "(subtitle_result->'ass_key' IS NULL OR subtitle_result->'ass_key'='null'::jsonb OR "
        "subtitle_result->>'ass_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.ass') END END AS receipt_valid,"
        "CASE WHEN subtitle_job IS NOT NULL AND subtitle_result->'no_speech' IS DISTINCT FROM 'true'::jsonb "
        "AND subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' "
        "AND subtitle_result->>'ass_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.ass' THEN subtitle_result->>'ass_key' END AS receipt_ass,"
        "CASE WHEN subtitle_job IS NOT NULL AND subtitle_result->'no_speech' IS DISTINCT FROM 'true'::jsonb "
        "AND subtitle_result->>'srt_key'='v2/sub/'||task_id::text||'/'||subtitle_job::text||'/subtitle.srt' THEN subtitle_result->>'srt_key' END AS receipt_srt FROM resume), ";
    static const char claim_normal_suffix[] =
        "chosen AS (SELECT keys.*,COALESCE(prepared_ass,old_prepared_ass,current_ass) AS ass_key,current_srt AS srt_key,"
        "CASE WHEN render_profile->'burn_in'='true'::jsonb AND COALESCE(prepared_ass,old_prepared_ass,current_ass) IS NOT NULL THEN 'burn_in' "
        "WHEN render_profile->'soft_sub'='true'::jsonb AND current_srt IS NOT NULL THEN 'soft_sub' ELSE 'noop' END AS render_mode FROM keys), "
        "specs AS (SELECT chosen.*,jsonb_build_object('schema_version',1,'render_job_id',job_id,'task_id',task_id,'mode',render_mode,"
        "'request',jsonb_build_object('runtime_profile',true,'native_profile_frozen',COALESCE(render_spec ? 'native_render_profile' OR render_spec#>>'{request,native_profile_frozen}'='true',false),"
        "'burn_in',render_profile->'burn_in','soft_sub',render_profile->'soft_sub','input_key',source_key,'srt_key',srt_key,'ass_key',ass_key,'render',render_profile),"
        "'artifacts',(SELECT COALESCE(jsonb_agg(jsonb_build_object('role',v.role,'storage_key',v.key,'size_bytes',a.size_bytes,'sha256',a.sha256,"
        "'download_url','/render-workers/v1/executions/'||chosen.id::text||'/artifacts/'||v.role) ORDER BY v.ordinality),'[]'::jsonb) "
        "FROM (VALUES (1,'input',source_key),(2,'ass',CASE WHEN render_mode='burn_in' THEN ass_key END),(3,'srt',CASE WHEN render_mode='soft_sub' THEN srt_key END)) v(ordinality,role,key) "
        "LEFT JOIN LATERAL (SELECT size_bytes,sha256 FROM assets WHERE task_id=chosen.task_id AND storage_key=v.key ORDER BY created_at DESC,id DESC LIMIT 1) a ON true WHERE v.key IS NOT NULL)) AS spec "
        "FROM chosen) ";
    static const char claim_normal_proofs[] =
        "SELECT specs.spec::text,specs.render_mode,specs.job_id::text,k.key,a.sha256,a.size_bytes::text,a.id::text "
        "FROM specs LEFT JOIN LATERAL (VALUES "
        "(1,'video_raw',CASE WHEN specs.cfg ? 'subtitle_resume_plan' OR specs.cfg ? 'after_render_publish' THEN specs.source_key END),"
        "(2,'subtitle_ass',specs.receipt_ass),(3,'subtitle_srt',specs.receipt_srt),"
        "(4,'subtitle_ass',COALESCE(specs.prepared_ass,specs.old_prepared_ass))) k(ord,kind,key) ON k.key IS NOT NULL "
        "LEFT JOIN LATERAL (SELECT id,sha256,size_bytes FROM assets WHERE task_id=specs.task_id "
        "AND kind::text=k.kind AND storage_key=k.key ORDER BY created_at DESC,id DESC LIMIT 1) a ON true "
        "WHERE specs.source_key IS NOT NULL AND specs.receipt_valid "
        "AND jsonb_typeof(specs.render_profile->'burn_in')='boolean' AND jsonb_typeof(specs.render_profile->'soft_sub')='boolean' "
        "AND jsonb_typeof(specs.render_profile->'video_codec')='string' AND jsonb_typeof(specs.render_profile->'use_intel_gpu')='boolean' "
        "AND jsonb_typeof(specs.render_profile->'ass_style')='string' "
        "AND (NOT (specs.render_spec ? 'native_render_profile') OR jsonb_typeof(specs.render_spec->'native_render_profile')='object') "
        "AND (specs.render_spec#>>'{request,native_profile_frozen}' IS DISTINCT FROM 'true' OR "
        "jsonb_typeof(specs.render_spec#>'{request,render}')='object') "
        "AND COALESCE(jsonb_typeof(specs.render_profile->'video_crf'),'null') IN ('number','null') "
        "AND COALESCE(jsonb_typeof(specs.render_profile->'video_preset'),'null') IN ('string','null') "
        "AND COALESCE(jsonb_typeof(specs.render_profile->'rate_control'),'null') IN ('string','null') "
        "AND COALESCE(jsonb_typeof(specs.render_profile->'bitrate_kbps'),'null') IN ('number','null') "
        "AND NOT (specs.render_profile->'burn_in'='true'::jsonb AND specs.srt_key IS NOT NULL AND specs.ass_key IS NULL) "
        "AND EXISTS(SELECT 1 FROM assets WHERE task_id=specs.task_id AND storage_key=specs.source_key) "
        "AND CASE WHEN specs.cfg ? 'after_render_publish' THEN ("
        "jsonb_typeof(specs.cfg->'after_render_input')='object' "
        "AND jsonb_typeof(specs.cfg->'after_render_input'->'key')='string' "
        "AND jsonb_typeof(specs.cfg->'after_render_input'->'sha256')='string' "
        "AND specs.source_key=(SELECT a.storage_key FROM assets a WHERE a.task_id=specs.task_id "
        "AND a.kind::text='video_raw' ORDER BY a.created_at DESC,a.id DESC LIMIT 1) "
        "AND (SELECT a.sha256 FROM assets a WHERE a.task_id=specs.task_id AND a.kind::text='video_raw' "
        "AND a.storage_key=specs.source_key ORDER BY a.created_at DESC,a.id DESC LIMIT 1)="
        "specs.cfg->'after_render_input'->>'sha256') "
        "WHEN specs.cfg ? 'subtitle_resume_plan' THEN "
        "(SELECT a.sha256 FROM assets a WHERE a.task_id=specs.task_id AND a.kind::text='video_raw' "
        "AND a.storage_key=specs.source_key ORDER BY a.created_at DESC,a.id DESC LIMIT 1)="
        "specs.cfg->'subtitle_resume_plan'->'video'->>'sha256' ELSE true END "
        "AND (specs.ass_key IS NULL OR EXISTS(SELECT 1 FROM assets WHERE task_id=specs.task_id AND storage_key=specs.ass_key)) "
        "AND (specs.srt_key IS NULL OR EXISTS(SELECT 1 FROM assets WHERE task_id=specs.task_id AND storage_key=specs.srt_key)) "
        "ORDER BY k.ord";
    static const char lease[] =
        "UPDATE vr2_render_executions SET worker_id=$1::uuid,fence_token=$2,attempt=attempt+1,"
        "state='running',progress=0,lease_until=clock_timestamp()+interval '240 seconds',"
        "mode=$4,render_spec=COALESCE($5::jsonb,render_spec),last_error=NULL,updated_at=clock_timestamp() "
        "WHERE id=$3::uuid";
    /* A queued delay has no worker or live fence and consumes no slot. After
     * five bad preparations render_recovery owns the terminal transition. */
    static const char defer_invalid[] =
        "UPDATE vr2_render_executions SET worker_id=NULL,fence_token=NULL,attempt=attempt+1,"
        "state='queued',progress=0,lease_until=clock_timestamp()+interval '30 seconds',"
        "last_error='invalid remote render specification or input',updated_at=clock_timestamp() "
        "WHERE id=$1::uuid";
    /* Per-input, cross-process cooldown, longer than the 5s poll interval:
     * no remote execution happened, so do not charge an attempt. A global
     * storage outage still returns 500, but
     * failing high-priority inputs cannot hide healthy work on later polls. */
    static const char defer_io[] =
        "UPDATE vr2_render_executions SET worker_id=NULL,fence_token=NULL,"
        "state='queued',progress=0,lease_until=clock_timestamp()+interval '30 seconds',"
        "last_error='temporary local input I/O error; retry scheduled',updated_at=clock_timestamp() "
        "WHERE id=$1::uuid";
    vr_json_document *request = NULL;
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    vr_error error;
    char auth_hash[65] = {0}, fence[65] = {0};
    vr_db_result *candidate = NULL, *snapshot = NULL, *confirmed = NULL;
    char *prepared = NULL;
    unsigned char digest[32] = {0};
    size_t response_length = 0U;
    int code = 500;
    char claim_normal[sizeof(claim_normal_prefix) + sizeof(claim_normal_profile) +
                      sizeof(claim_normal_resume) + sizeof(claim_normal_keys) +
                      sizeof(claim_normal_suffix) + sizeof(claim_normal_proofs) - 5U];
    size_t claim_normal_offset = 0U;
    memcpy(claim_normal, claim_normal_prefix, sizeof(claim_normal_prefix) - 1U);
    claim_normal_offset = sizeof(claim_normal_prefix) - 1U;
    memcpy(claim_normal + claim_normal_offset, claim_normal_profile,
           sizeof(claim_normal_profile) - 1U);
    claim_normal_offset += sizeof(claim_normal_profile) - 1U;
    memcpy(claim_normal + claim_normal_offset, claim_normal_resume,
           sizeof(claim_normal_resume) - 1U);
    claim_normal_offset += sizeof(claim_normal_resume) - 1U;
    memcpy(claim_normal + claim_normal_offset, claim_normal_keys,
           sizeof(claim_normal_keys) - 1U);
    claim_normal_offset += sizeof(claim_normal_keys) - 1U;
    memcpy(claim_normal + claim_normal_offset, claim_normal_suffix,
           sizeof(claim_normal_suffix) - 1U);
    claim_normal_offset += sizeof(claim_normal_suffix) - 1U;
    memcpy(claim_normal + claim_normal_offset, claim_normal_proofs,
           sizeof(claim_normal_proofs));
    vr_error_clear(&error);
    if (response == NULL) return 422;
    *response = NULL;
    if (db == NULL || storage_root == NULL || worker_id == NULL || body == NULL ||
        !vr_json_parse(body, body_length, 2U * 1024U * 1024U, &request, &error)) return 422;
    if (!vr_json_root_is_object(request)) {
        vr_json_document_free(request);
        return 422;
    }
    if (!claim_request_shape(request)) {
        code = 422;
        goto done;
    }
    if (authorization == NULL || strncmp(authorization, "Bearer ", 7U) != 0 ||
        strlen(authorization + 7U) != 64U) { code = 401; goto done; }
    for (size_t i = 0U; i < 64U; ++i)
        if (!isxdigit((unsigned char)authorization[i + 7U])) { code = 401; goto done; }
    if (!vr_crypto_sha256((const unsigned char *)authorization + 7U, 64U, digest)) goto done;
    hex_bytes(digest, sizeof(digest), auth_hash);
    vr_crypto_clear(digest, sizeof(digest));
    enum { MAX_PICKS = 8 };
    char skip[3 + MAX_PICKS * 37] = "{}";
    int rejected = 0;
    for (int pass = 0; pass < MAX_PICKS; ++pass) {
        vr_db_result_free(candidate); candidate = NULL;
        vr_db_result_free(snapshot); snapshot = NULL;
        vr_db_result_free(confirmed); confirmed = NULL;
        vr_db_result_free(row); row = NULL;
        free(prepared); prepared = NULL;
        vr_error_clear(&error);
        int status = pick(db, &tx, worker_id, auth_hash, request, skip, &candidate, &error);
        if (status == 204) goto no_work;
        if (status == 206) {
            skip_candidate(skip, sizeof(skip), candidate);
            vr_db_transaction_rollback(tx); tx = NULL;
            continue;
        }
        if (status != 200) { code = status; goto done; }
        const char *id = vr_db_result_value(candidate, 0, 0, NULL);
        const char *mode = vr_db_result_value(candidate, 0, 1, NULL);
        if (!id || !uuid_text(id, strlen(id)) || !mode) goto done;
        bool p2 = !strcmp(mode, "dub_burn_in");
        const char *query = p2 ? claim_p2 : claim_normal;
        if (!vr_db_transaction_query(tx, query, 1, &id, &snapshot, &error)) goto done;
        struct inspection item = {.db = db, .id = id};
        bool inspecting = start_inspection(&item);
        vr_db_transaction_rollback(tx); tx = NULL;

        int validation = 204;
        if (inspecting) {
            validation = prepare_spec(snapshot, storage_root, p2, &prepared, &error);
            end_inspection(&item);
        }
        if (!inspecting || validation == 500) {
            if (validation == 500 && !error.system_errno) goto done;
            if (!inspecting) {
                skip_candidate(skip, sizeof(skip), candidate);
                continue;
            }
        }
        status = pick(db, &tx, worker_id, auth_hash, request, skip, &confirmed, &error);
        if (status == 204) goto no_work;
        if (status == 206) {
            skip_candidate(skip, sizeof(skip), confirmed);
            vr_db_transaction_rollback(tx); tx = NULL;
            continue;
        }
        if (status != 200) { code = status; goto done; }
        /* The second picker holds the execution row lock through commit.
         * Never apply stale bytes (or a stale failure) to a changed row. */
        if (!same_result(candidate, confirmed, 3)) {
            vr_db_transaction_rollback(tx); tx = NULL;
            continue;
        }
        if (!vr_db_transaction_query(tx, query, 1, &id, &row, &error)) goto done;
        if (!same_result(snapshot, row, SPEC_COLS)) {
            vr_db_transaction_rollback(tx); tx = NULL;
            continue;
        }
        vr_db_result_free(row); row = NULL;
        if (validation == 500) {
            if (!vr_db_transaction_query(tx, defer_io, 1, &id, &row, &error)) goto done;
        } else if (validation == 409) {
            if (!vr_db_transaction_query(tx, defer_invalid, 1, &id, &row, &error)) goto done;
        } else {
            const char *args[] = {worker_id, fence, id,
                vr_db_result_value(snapshot, 0, SPEC_MODE, NULL), prepared};
            if (!make_fence(fence) || !vr_db_transaction_query(tx, lease, 5, args, &row, &error)) goto done;
        }
        unsigned long affected = 0;
        if (!vr_db_result_affected_rows(row, &affected) || affected != 1) goto done;
        if (validation == 200 && !response_json(tx, id, worker_id, fence, response,
                                                &response_length, &error)) goto done;
        bool committed = vr_db_transaction_commit(tx, &error);
        tx = NULL;
        if (!committed) { free(*response); *response = NULL; goto done; }
        if (validation == 200) { code = 200; goto done; }
        if (validation == 500 || !rejected) rejected = validation;
    }
    code = rejected ? rejected : 409;
    goto done;
no_work:
    if (rejected) { code = rejected; goto done; }
    *response = strdup(empty_claim);
    code = *response == NULL ? 500 : 200;
done:
    if (tx != NULL) vr_db_transaction_rollback(tx);
    vr_db_result_free(candidate);
    vr_db_result_free(snapshot);
    vr_db_result_free(confirmed);
    vr_db_result_free(row);
    free(prepared);
    vr_json_document_free(request);
    if (code == 200 && *response == NULL) code = 500;
    vr_crypto_clear(auth_hash, sizeof(auth_hash));
    vr_crypto_clear(fence, sizeof(fence));
    return code;
}
