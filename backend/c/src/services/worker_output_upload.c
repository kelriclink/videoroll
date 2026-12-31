#define _GNU_SOURCE

#include "videoroll/render_management.h"

#include "videoroll/artifact_commit.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define VR_WORKER_UPLOAD_MAX_BYTES (256ULL * 1024ULL * 1024ULL * 1024ULL)
#define VR_WORKER_UPLOAD_HEADERS 8192U
#define VR_WORKER_UPLOAD_PROBE_MAX (1024U * 1024U)

typedef enum {
    MP_INITIAL = 0,
    MP_HEADERS,
    MP_DATA,
    MP_SUFFIX,
    MP_FINAL,
    MP_FINAL_CR,
    MP_DONE,
    MP_BAD
} multipart_state;

typedef enum {
    PART_SKIP = 0,
    PART_FILE,
    PART_FENCE
} multipart_part;

struct vr_worker_output_upload {
    vr_db_pool *db;
    char *root;
    char *ffprobe;
    char execution_id[37];
    char worker_id[37];
    char task_id[37];
    char workflow_id[37];
    char job_id[37];
    char mode[64];
    char stage[16];
    char kind[32];
    char storage_key[160];
    char temp_name[128];
    char dest_name[96];
    char *temp_path;
    int directory_fd;
    int file_fd;
    bool temp_exists;
    bool saw_file;
    bool saw_fence;
    uint64_t file_size;
    int stream_error;
    char fence[65];
    size_t fence_length;
    EVP_MD_CTX *digest;
    unsigned char final_digest[32];
    char digest_hex[65];
    char boundary[72];
    size_t boundary_length;
    char initial[80];
    size_t initial_length;
    size_t initial_offset;
    unsigned char delimiter[80];
    size_t delimiter_length;
    size_t delimiter_prefix[80];
    unsigned char pending[80];
    size_t pending_length;
    char headers[VR_WORKER_UPLOAD_HEADERS];
    size_t headers_length;
    multipart_state parser_state;
    multipart_part part;
    unsigned char suffix_first;
    size_t suffix_length;
};

static const char *const DETAIL_INTERNAL = "internal server error";

static void upload_set_detail(const char **detail, const char *message) {
    if (detail != NULL) *detail = message;
}

static void upload_hex(const unsigned char *bytes, size_t length, char *output) {
    static const char digits[] = "0123456789abcdef";
    for (size_t index = 0U; index < length; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 15U];
    }
    output[length * 2U] = '\0';
}

static bool uuid_text(const char *value, size_t length) {
    if (value == NULL || length != 36U) return false;
    for (size_t index = 0U; index < length; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (value[index] != '-') return false;
        } else if (!isxdigit((unsigned char)value[index])) {
            return false;
        }
    }
    return true;
}

static bool copy_db_text(const vr_db_result *row, size_t column,
                         char *output, size_t capacity) {
    size_t length = 0U;
    const char *value;
    if (row == NULL || output == NULL || capacity == 0U ||
        vr_db_result_rows(row) != 1U || vr_db_result_is_null(row, 0U, column))
        return false;
    value = vr_db_result_value(row, 0U, column, &length);
    if (value == NULL || length >= capacity) return false;
    memcpy(output, value, length);
    output[length] = '\0';
    return true;
}

static bool same_fence(const char *saved, const char *received, size_t length) {
    const size_t saved_length = saved == NULL ? 0U : strlen(saved);
    return length == saved_length && length > 0U &&
        vr_crypto_constant_time_equal((const unsigned char *)saved,
                                      (const unsigned char *)received, length);
}

static int open_or_make_directory(int parent, const char *name) {
    struct stat status;
    int cause;
    if (mkdirat(parent, name, 0700) != 0 && errno != EEXIST) return -1;
    int next = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (next < 0) {
        cause = errno;
        if (fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(status.st_mode)) errno = ELOOP;
        else errno = cause;
        return -1;
    }
    if (fstat(next, &status) != 0 || !S_ISDIR(status.st_mode)) {
        (void)close(next);
        errno = ENOTDIR;
        return -1;
    }
    if (!vr_artifact_sync(parent)) {
        cause = errno;
        (void)close(next);
        errno = cause;
        return -1;
    }
    return next;
}

static bool create_upload_file(vr_worker_output_upload *upload) {
    unsigned char random_bytes[16];
    char random_hex[33];
    int root_fd = -1;
    int v2_fd = -1;
    int render_fd = -1;
    struct stat existing;
    bool okay = false;
    size_t path_length;

    if (!vr_crypto_random_bytes(random_bytes, sizeof(random_bytes))) goto done;
    upload_hex(random_bytes, sizeof(random_bytes), random_hex);
    (void)snprintf(upload->dest_name, sizeof(upload->dest_name), "remote-%s.%s",
                   upload->execution_id,
                   strcmp(upload->mode, "soft_sub") == 0 ? "mkv" : "mp4");
    (void)snprintf(upload->temp_name, sizeof(upload->temp_name),
                   "remote-%s.%s.uploading", upload->execution_id, random_hex);
    (void)snprintf(upload->storage_key, sizeof(upload->storage_key),
                   "v2/render/%s/%s", upload->task_id, upload->dest_name);

    root_fd = open(upload->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) goto done;
    v2_fd = open_or_make_directory(root_fd, "v2");
    if (v2_fd < 0) goto done;
    render_fd = open_or_make_directory(v2_fd, "render");
    if (render_fd < 0) goto done;
    upload->directory_fd = open_or_make_directory(render_fd, upload->task_id);
    if (upload->directory_fd < 0) goto done;
    if (fstatat(upload->directory_fd, upload->dest_name, &existing,
                AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existing.st_mode)) {
            errno = ELOOP;
            goto done;
        }
    } else if (errno != ENOENT) {
        goto done;
    }
    upload->file_fd = openat(upload->directory_fd, upload->temp_name,
                             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                             0600);
    if (upload->file_fd < 0) goto done;
    upload->temp_exists = true;
    path_length = strlen(upload->root) + strlen(upload->task_id) +
        strlen(upload->temp_name) + sizeof("/v2/render//");
    upload->temp_path = malloc(path_length);
    if (upload->temp_path == NULL) goto done;
    if (snprintf(upload->temp_path, path_length, "%s/v2/render/%s/%s",
                 upload->root, upload->task_id, upload->temp_name) < 0) goto done;
    okay = true;
done:
    if (root_fd >= 0) (void)close(root_fd);
    if (v2_fd >= 0) (void)close(v2_fd);
    if (render_fd >= 0) (void)close(render_fd);
    vr_crypto_clear(random_bytes, sizeof(random_bytes));
    vr_crypto_clear(random_hex, sizeof(random_hex));
    return okay;
}

static bool parse_boundary(vr_worker_output_upload *upload, const char *content_type) {
    const char *cursor;
    const char *end;
    size_t length;
    if (content_type == NULL || strncasecmp(content_type, "multipart/form-data", 19U) != 0 ||
        (content_type[19] != '\0' && content_type[19] != ';' &&
         !isspace((unsigned char)content_type[19]))) return false;
    cursor = content_type + 19U;
    end = content_type + strlen(content_type);
    while (cursor < end) {
        while (cursor < end && (*cursor == ';' || isspace((unsigned char)*cursor))) ++cursor;
        if ((size_t)(end - cursor) >= 9U && strncasecmp(cursor, "boundary=", 9U) == 0) {
            cursor += 9U;
            if (cursor < end && *cursor == '"') {
                ++cursor;
                const char *close = memchr(cursor, '"', (size_t)(end - cursor));
                if (close == NULL) return false;
                length = (size_t)(close - cursor);
            } else {
                const char *close = cursor;
                while (close < end && *close != ';' && !isspace((unsigned char)*close)) ++close;
                length = (size_t)(close - cursor);
            }
            if (length == 0U || length > 70U) return false;
            for (size_t index = 0U; index < length; ++index) {
                const unsigned char value = (unsigned char)cursor[index];
                if (value < 0x21U || value > 0x7eU || value == '"') return false;
            }
            memcpy(upload->boundary, cursor, length);
            upload->boundary[length] = '\0';
            upload->boundary_length = length;
            upload->initial_length = 2U + length + 2U;
            upload->initial[0] = '-';
            upload->initial[1] = '-';
            memcpy(upload->initial + 2U, upload->boundary, length);
            upload->initial[2U + length] = '\r';
            upload->initial[3U + length] = '\n';
            upload->delimiter[0] = '\r';
            upload->delimiter[1] = '\n';
            upload->delimiter[2] = '-';
            upload->delimiter[3] = '-';
            memcpy(upload->delimiter + 4U, upload->boundary, length);
            upload->delimiter_length = 4U + length;
            upload->delimiter_prefix[0] = 0U;
            for (size_t index = 1U, matched = 0U; index < upload->delimiter_length; ++index) {
                while (matched > 0U && upload->delimiter[index] != upload->delimiter[matched])
                    matched = upload->delimiter_prefix[matched - 1U];
                if (upload->delimiter[index] == upload->delimiter[matched]) ++matched;
                upload->delimiter_prefix[index] = matched;
            }
            return true;
        }
        while (cursor < end && *cursor != ';') ++cursor;
    }
    return false;
}

static bool multipart_header_part(vr_worker_output_upload *upload) {
    const char *cursor = upload->headers;
    const char *limit = upload->headers + upload->headers_length;
    bool found_name = false;
    char name[64] = {0};
    while (cursor < limit) {
        const char *line_end = cursor;
        while (line_end + 1 < limit &&
               !(line_end[0] == '\r' && line_end[1] == '\n')) ++line_end;
        const bool has_crlf = line_end + 1 < limit;
        if (!has_crlf) line_end = limit;
        if (line_end == cursor) break;
        const size_t line_length = (size_t)(line_end - cursor);
        if (line_length >= 20U && strncasecmp(cursor, "Content-Disposition:", 20U) == 0) {
            const char *param = cursor + 20U;
            const char *line_limit = cursor + line_length;
            while (param + 5U <= line_limit) {
                if (strncasecmp(param, "name=", 5U) == 0) {
                    const char *value = param + 5U;
                    const char *value_end;
                    if (value < line_limit && *value == '"') {
                        ++value;
                        value_end = memchr(value, '"', (size_t)(line_limit - value));
                        if (value_end == NULL) return false;
                    } else {
                        value_end = value;
                        while (value_end < line_limit && *value_end != ';' &&
                               !isspace((unsigned char)*value_end)) ++value_end;
                    }
                    const size_t name_length = (size_t)(value_end - value);
                    if (name_length >= sizeof(name)) return false;
                    memcpy(name, value, name_length);
                    name[name_length] = '\0';
                    found_name = true;
                    break;
                }
                ++param;
            }
        }
        if (!has_crlf) break;
        cursor = line_end + 2;
    }
    upload->part = PART_SKIP;
    if (found_name) {
        if (strcmp(name, "file") == 0) {
            if (upload->saw_file) return false;
            upload->saw_file = true;
            upload->part = PART_FILE;
        } else if (strcmp(name, "fence_token") == 0) {
            if (upload->saw_fence) return false;
            upload->saw_fence = true;
            upload->part = PART_FENCE;
        } else {
            return false;
        }
    }
    upload->headers_length = 0U;
    upload->parser_state = MP_DATA;
    return true;
}

static bool sink_part_data(vr_worker_output_upload *upload,
                           const unsigned char *data, size_t length) {
    if (length == 0U || upload->part == PART_SKIP) return true;
    if (upload->part == PART_FENCE) {
        if (length > 64U - upload->fence_length) {
            upload->stream_error = 400;
            return false;
        }
        memcpy(upload->fence + upload->fence_length, data, length);
        upload->fence_length += length;
        return true;
    }
    if ((uint64_t)length > VR_WORKER_UPLOAD_MAX_BYTES - upload->file_size) {
        upload->stream_error = 400;
        return false;
    }
    size_t offset = 0U;
    while (offset < length) {
        ssize_t written = write(upload->file_fd, data + offset, length - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            upload->stream_error = 500;
            return false;
        }
        offset += (size_t)written;
    }
    if (EVP_DigestUpdate(upload->digest, data, length) != 1) {
        upload->stream_error = 500;
        return false;
    }
    upload->file_size += (uint64_t)length;
    return true;
}

static int upload_preflight(vr_worker_output_upload *upload,
                            const char *authorization, const char **detail) {
    static const char query[] =
        "SELECT w.id::text,e.task_id::text,e.workflow_id::text,e.job_id::text,e.mode,"
        "COALESCE(e.state IN ('running','uploading') AND e.fence_token IS NOT NULL "
        "AND e.fence_token<>'' AND e.lease_until>clock_timestamp(),false) "
        "FROM vr2_render_workers w JOIN vr2_render_executions e ON e.worker_id=w.id "
        "WHERE w.credential_hash=$1 AND w.enabled=true AND e.id=$2::uuid";
    unsigned char digest[32] = {0};
    char hash[65] = {0};
    vr_db_result *row = NULL;
    vr_error error;
    const char *token;
    int status = 500;
    if (authorization == NULL || strncmp(authorization, "Bearer ", 7U) != 0) {
        upload_set_detail(detail, "not authorized");
        return 401;
    }
    token = authorization + 7U;
    if (strlen(token) != 64U) {
        upload_set_detail(detail, "not authorized");
        return 401;
    }
    for (size_t index = 0U; index < 64U; ++index) {
        if (!isxdigit((unsigned char)token[index])) {
            upload_set_detail(detail, "not authorized");
            return 401;
        }
    }
    if (!vr_crypto_sha256((const unsigned char *)token, 64U, digest)) goto done;
    upload_hex(digest, sizeof(digest), hash);
    vr_error_clear(&error);
    if (!vr_db_query_params(upload->db, query, 2,
            (const char *const[]){hash, upload->execution_id}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 401;
        upload_set_detail(detail, "not authorized");
        goto done;
    }
    if (!copy_db_text(row, 0U, upload->worker_id, sizeof(upload->worker_id)) ||
        !copy_db_text(row, 1U, upload->task_id, sizeof(upload->task_id)) ||
        !copy_db_text(row, 2U, upload->workflow_id, sizeof(upload->workflow_id)) ||
        !copy_db_text(row, 3U, upload->job_id, sizeof(upload->job_id)) ||
        !copy_db_text(row, 4U, upload->mode, sizeof(upload->mode))) goto done;
    if (!uuid_text(upload->worker_id, strlen(upload->worker_id)) ||
        !uuid_text(upload->task_id, strlen(upload->task_id)) ||
        !uuid_text(upload->workflow_id, strlen(upload->workflow_id)) ||
        !uuid_text(upload->job_id, strlen(upload->job_id))) goto done;
    if (strcmp(vr_db_result_value(row, 0U, 5U, NULL), "t") != 0) {
        status = 409;
        upload_set_detail(detail, "conflict: remote render fence or lease expired");
        goto done;
    }
    (void)snprintf(upload->stage, sizeof(upload->stage), "%s",
                   strcmp(upload->mode, "dub_burn_in") == 0 ? "dubbing" : "render");
    (void)snprintf(upload->kind, sizeof(upload->kind), "%s",
                   strcmp(upload->mode, "dub_burn_in") == 0 ? "video_dubbed" : "video_final");
    status = 200;
done:
    vr_db_result_free(row);
    vr_crypto_clear(digest, sizeof(digest));
    vr_crypto_clear(hash, sizeof(hash));
    if (status == 500) upload_set_detail(detail, DETAIL_INTERNAL);
    return status;
}

static bool read_ffprobe(vr_worker_output_upload *upload, vr_json_document **document) {
    int pipes[2] = {-1, -1};
    int devnull = -1;
    pid_t child;
    int child_status = 0;
    bool too_large = false;
    char *output = malloc(VR_WORKER_UPLOAD_PROBE_MAX + 1U);
    size_t output_length = 0U;
    bool okay = false;
    vr_error error;
    if (output == NULL || pipe(pipes) != 0) goto done;
    child = fork();
    if (child < 0) goto done;
    if (child == 0) {
        (void)close(pipes[0]);
        devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) (void)dup2(devnull, STDERR_FILENO);
        if (dup2(pipes[1], STDOUT_FILENO) < 0) _exit(126);
        (void)close(pipes[1]);
        execlp(upload->ffprobe, upload->ffprobe, "-v", "error", "-show_entries",
               "format=duration,format_name:stream=codec_type,codec_name", "-of", "json",
               upload->temp_path, (char *)NULL);
        _exit(127);
    }
    (void)close(pipes[1]);
    pipes[1] = -1;
    for (;;) {
        char scratch[8192];
        ssize_t count = read(pipes[0], scratch, sizeof(scratch));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) goto wait_child;
        if (count == 0) break;
        if ((size_t)count > VR_WORKER_UPLOAD_PROBE_MAX - output_length) {
            too_large = true;
            continue;
        }
        memcpy(output + output_length, scratch, (size_t)count);
        output_length += (size_t)count;
    }
wait_child:
    (void)close(pipes[0]);
    pipes[0] = -1;
    while (waitpid(child, &child_status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0 || too_large ||
        output_length == 0U) goto done;
    output[output_length] = '\0';
    vr_error_clear(&error);
    if (!vr_json_parse(output, output_length, VR_WORKER_UPLOAD_PROBE_MAX,
                       document, &error) || !vr_json_root_is_object(*document)) goto done;
    okay = true;
done:
    if (pipes[0] >= 0) (void)close(pipes[0]);
    if (pipes[1] >= 0) (void)close(pipes[1]);
    if (devnull >= 0) (void)close(devnull);
    if (output != NULL) {
        OPENSSL_cleanse(output, VR_WORKER_UPLOAD_PROBE_MAX + 1U);
        free(output);
    }
    return okay;
}

static bool validate_media(vr_worker_output_upload *upload) {
    vr_json_document *document = NULL;
    vr_json_value root;
    vr_json_value streams;
    vr_json_value format;
    const char *duration_text;
    const char *format_name;
    size_t duration_length = 0U;
    size_t format_length = 0U;
    size_t stream_count = 0U;
    char duration_buffer[64];
    char *duration_end = NULL;
    double duration;
    bool video = false;
    bool audio = false;
    bool soft_sub = false;
    bool okay = false;
    if (!read_ffprobe(upload, &document)) goto done;
    root = vr_json_root_value(document);
    streams = vr_json_object_get_value(document, root, "streams");
    format = vr_json_object_get_value(document, root, "format");
    if (!vr_json_value_is_array(document, streams) ||
        !vr_json_value_is_object(document, format)) goto done;
    stream_count = vr_json_value_size(document, streams);
    for (size_t index = 0U; index < stream_count; ++index) {
        vr_json_value item = vr_json_array_get_value(document, streams, index);
        vr_json_value type_value = vr_json_object_get_value(document, item, "codec_type");
        vr_json_value codec_value = vr_json_object_get_value(document, item, "codec_name");
        const char *type = NULL;
        const char *codec = NULL;
        size_t type_length = 0U;
        size_t codec_length = 0U;
        if (!vr_json_value_is_object(document, item) ||
            !vr_json_value_is_string(document, type_value, &type, &type_length)) continue;
        if (type_length == 5U && memcmp(type, "video", 5U) == 0) video = true;
        if (type_length == 5U && memcmp(type, "audio", 5U) == 0) audio = true;
        if (type_length == 8U && memcmp(type, "subtitle", 8U) == 0 &&
            vr_json_value_is_string(document, codec_value, &codec, &codec_length) &&
            codec_length == 6U && memcmp(codec, "subrip", 6U) == 0) soft_sub = true;
    }
    vr_json_value duration_value = vr_json_object_get_value(document, format, "duration");
    if (!vr_json_value_is_string(document, duration_value, &duration_text, &duration_length) ||
        duration_length == 0U || duration_length >= sizeof(duration_buffer)) goto done;
    memcpy(duration_buffer, duration_text, duration_length);
    duration_buffer[duration_length] = '\0';
    errno = 0;
    duration = strtod(duration_buffer, &duration_end);
    if (errno != 0 || duration_end == duration_buffer || *duration_end != '\0' ||
        !isfinite(duration) || duration < 0.1 || !video) goto done;
    if (strcmp(upload->mode, "soft_sub") == 0) {
        if (!vr_json_value_is_string(document,
                vr_json_object_get_value(document, format, "format_name"),
                &format_name, &format_length)) goto done;
        bool matroska = false;
        size_t start = 0U;
        for (size_t index = 0U; index <= format_length; ++index) {
            if (index == format_length || format_name[index] == ',') {
                if (index - start == 8U && memcmp(format_name + start, "matroska", 8U) == 0)
                    matroska = true;
                start = index + 1U;
            }
        }
        if (!matroska || !soft_sub) goto done;
    }
    if (strcmp(upload->kind, "video_dubbed") == 0 && !audio) goto done;
    okay = true;
done:
    vr_json_document_free(document);
    return okay;
}

static bool emit_data(vr_worker_output_upload *upload, const unsigned char *bytes,
                      size_t length) {
    return sink_part_data(upload, bytes, length);
}

static bool feed_data_byte(vr_worker_output_upload *upload, unsigned char byte) {
    while (upload->pending_length > 0U &&
           byte != upload->delimiter[upload->pending_length]) {
        const size_t fallback = upload->delimiter_prefix[upload->pending_length - 1U];
        const size_t emit = upload->pending_length - fallback;
        if (!emit_data(upload, upload->pending, emit)) return false;
        if (fallback > 0U)
            memmove(upload->pending, upload->pending + emit, fallback);
        upload->pending_length = fallback;
    }
    if (byte == upload->delimiter[upload->pending_length]) {
        upload->pending[upload->pending_length++] = byte;
        if (upload->pending_length == upload->delimiter_length) {
            upload->pending_length = 0U;
            upload->parser_state = MP_SUFFIX;
            upload->suffix_length = 0U;
        }
        return true;
    }
    return emit_data(upload, &byte, 1U);
}

static int parser_error(const char **detail, const char *message) {
    upload_set_detail(detail, message);
    return 400;
}

int vr_worker_output_upload_begin(vr_db_pool *db, const char *storage_root,
                                  const char *ffprobe_binary,
                                  const char *authorization,
                                  const char *execution_id,
                                  const char *content_type,
                                  vr_worker_output_upload **output,
                                  const char **detail) {
    vr_worker_output_upload *upload = NULL;
    char *canonical_root = NULL;
    if (output != NULL) *output = NULL;
    upload_set_detail(detail, DETAIL_INTERNAL);
    if (db == NULL || storage_root == NULL || ffprobe_binary == NULL ||
        authorization == NULL || execution_id == NULL || output == NULL || detail == NULL ||
        !uuid_text(execution_id, strlen(execution_id))) return 400;
    upload = calloc(1U, sizeof(*upload));
    if (upload == NULL) return 500;
    upload->db = db;
    upload->directory_fd = -1;
    upload->file_fd = -1;
    upload->parser_state = MP_INITIAL;
    memcpy(upload->execution_id, execution_id, 37U);
    int preflight_status = upload_preflight(upload, authorization, detail);
    if (preflight_status != 200) {
        vr_worker_output_upload_abort(upload);
        return preflight_status;
    }
    canonical_root = realpath(storage_root, NULL);
    if (canonical_root == NULL) goto internal_error;
    upload->root = canonical_root;
    canonical_root = NULL;
    upload->ffprobe = strdup(ffprobe_binary);
    if (upload->ffprobe == NULL) goto internal_error;
    if (!parse_boundary(upload, content_type)) {
        upload_set_detail(detail, "invalid input: invalid multipart form");
        vr_worker_output_upload_abort(upload);
        return 400;
    }
    if (!create_upload_file(upload)) {
        if (errno == ELOOP) {
            upload_set_detail(detail, "invalid input: symbolic link in storage path");
            vr_worker_output_upload_abort(upload);
            return 400;
        }
        goto internal_error;
    }
    upload->digest = EVP_MD_CTX_new();
    if (upload->digest == NULL || EVP_DigestInit_ex(upload->digest, EVP_sha256(), NULL) != 1)
        goto internal_error;
    *output = upload;
    *detail = NULL;
    return 200;
internal_error:
    free(canonical_root);
    vr_worker_output_upload_abort(upload);
    upload_set_detail(detail, DETAIL_INTERNAL);
    return 500;
}

int vr_worker_output_upload_feed(vr_worker_output_upload *upload,
                                 const void *data, size_t length,
                                 const char **detail) {
    const unsigned char *bytes = data;
    upload_set_detail(detail, DETAIL_INTERNAL);
    if (upload == NULL || (data == NULL && length != 0U) || detail == NULL) return 500;
    for (size_t index = 0U; index < length; ++index) {
        const unsigned char value = bytes[index];
        switch (upload->parser_state) {
        case MP_INITIAL:
            if (upload->initial_offset >= upload->initial_length ||
                value != (unsigned char)upload->initial[upload->initial_offset++])
                return parser_error(detail, "invalid input: invalid multipart form");
            if (upload->initial_offset == upload->initial_length) {
                upload->parser_state = MP_HEADERS;
                upload->headers_length = 0U;
            }
            break;
        case MP_HEADERS:
            if (upload->headers_length >= sizeof(upload->headers) - 1U)
                return parser_error(detail, "invalid input: invalid multipart form");
            upload->headers[upload->headers_length++] = (char)value;
            upload->headers[upload->headers_length] = '\0';
            if (upload->headers_length >= 4U &&
                memcmp(upload->headers + upload->headers_length - 4U, "\r\n\r\n", 4U) == 0) {
                upload->headers_length -= 4U;
                upload->headers[upload->headers_length] = '\0';
                if (!multipart_header_part(upload))
                    return parser_error(detail, "invalid input: unexpected or duplicate render upload field");
            }
            break;
        case MP_DATA:
            if (!feed_data_byte(upload, value)) {
                if (upload->stream_error == 500) {
                    upload_set_detail(detail, DETAIL_INTERNAL);
                    return 500;
                }
                upload_set_detail(detail, upload->part == PART_FENCE
                    ? "invalid input: invalid or duplicate fence"
                    : "invalid input: remote render output exceeds 256GiB");
                return 400;
            }
            break;
        case MP_SUFFIX:
            if (upload->suffix_length == 0U) {
                upload->suffix_first = value;
                upload->suffix_length = 1U;
            } else {
                if (upload->suffix_first == '-' && value == '-') {
                    upload->parser_state = MP_FINAL;
                } else if (upload->suffix_first == '\r' && value == '\n') {
                    upload->parser_state = MP_HEADERS;
                    upload->headers_length = 0U;
                } else {
                    return parser_error(detail, "invalid input: invalid multipart form");
                }
                upload->suffix_length = 0U;
            }
            break;
        case MP_FINAL:
            if (value != '\r') return parser_error(detail, "invalid input: invalid multipart form");
            upload->parser_state = MP_FINAL_CR;
            break;
        case MP_FINAL_CR:
            if (value != '\n') return parser_error(detail, "invalid input: invalid multipart form");
            upload->parser_state = MP_DONE;
            break;
        case MP_DONE:
        case MP_BAD:
        default:
            return parser_error(detail, "invalid input: invalid multipart form");
        }
    }
    *detail = NULL;
    return 200;
}

int vr_worker_output_upload_finish(vr_worker_output_upload *upload,
                                   char **response, size_t *response_length,
                                   const char **detail) {
    static const char task_lock[] = "SELECT upper(status::text) FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char workflow_lock[] = "SELECT state='running' AND current_stage=$2 AND task_id=$3::uuid FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE";
    static const char job_lock[] = "SELECT state='awaiting' AND stage=$2 AND task_id=$3::uuid AND workflow_id=$4::uuid AND external_ticket=$5 FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE";
    static const char execution_lock[] =
        "SELECT fence_token,state,mode,uploaded_asset_id IS NULL,"
        "COALESCE(lease_until>clock_timestamp(),false) FROM vr2_render_executions "
        "WHERE id=$1::uuid AND worker_id=$2::uuid FOR UPDATE";
    vr_db_transaction *transaction = NULL;
    vr_db_result *row = NULL;
    vr_error error;
    char size_text[32];
    int status = 500;
    unsigned int final_digest_length = 0U;
    upload_set_detail(detail, DETAIL_INTERNAL);
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (upload == NULL || response == NULL || response_length == NULL || detail == NULL)
        return 500;
    if (upload->parser_state != MP_FINAL && upload->parser_state != MP_DONE) {
        upload_set_detail(detail, "invalid input: malformed multipart upload");
        return 400;
    }
    if (!upload->saw_file || !upload->saw_fence || upload->fence_length != 64U) {
        upload_set_detail(detail, !upload->saw_fence
            ? "invalid input: render upload fence absent"
            : "invalid input: render output file absent");
        return 400;
    }
    upload->fence[64] = '\0';
    if (upload->file_size == 0U) {
        upload_set_detail(detail, "invalid input: zero-byte render output invalid");
        return 400;
    }
    if (!vr_artifact_sync(upload->file_fd)) goto done;
    const int file_fd = upload->file_fd;
    upload->file_fd = -1;
    if (close(file_fd) != 0) goto done;
    if (EVP_DigestFinal_ex(upload->digest, upload->final_digest,
                           &final_digest_length) != 1 || final_digest_length != 32U)
        goto done;
    upload_hex(upload->final_digest, sizeof(upload->final_digest), upload->digest_hex);
    if (!validate_media(upload)) {
        status = 503;
        upload_set_detail(detail, "unavailable: ffprobe cannot parse or validate the rendered media");
        goto done;
    }
    (void)snprintf(size_text, sizeof(size_text), "%llu",
                   (unsigned long long)upload->file_size);
    vr_error_clear(&error);
    if (!vr_db_transaction_begin(upload->db, &transaction, &error) ||
        !vr_db_transaction_query(transaction, task_lock, 1,
            (const char *const[]){upload->task_id}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 409;
        upload_set_detail(detail, "conflict: render upload rejected after parent stopped");
        goto done;
    }
    const char *task_status = vr_db_result_value(row, 0U, 0U, NULL);
    if (task_status == NULL || strcmp(task_status, "CANCELED") == 0 ||
        strcmp(task_status, "FAILED") == 0 || strcmp(task_status, "PUBLISHED") == 0 ||
        strcmp(task_status, "PUBLISHING") == 0) {
        status = 409;
        upload_set_detail(detail, "conflict: render upload rejected after parent stopped");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, workflow_lock, 3,
            (const char *const[]){upload->workflow_id, upload->stage, upload->task_id},
            &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U ||
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        status = 409;
        upload_set_detail(detail, "conflict: render upload rejected after parent stopped");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, job_lock, 5,
            (const char *const[]){upload->job_id, upload->stage, upload->task_id,
                                  upload->workflow_id, upload->execution_id}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U ||
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        status = 409;
        upload_set_detail(detail, "conflict: render upload rejected after parent stopped");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, execution_lock, 2,
            (const char *const[]){upload->execution_id, upload->worker_id}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 401;
        upload_set_detail(detail, "not authorized");
        goto done;
    }
    const char *saved_fence = vr_db_result_value(row, 0U, 0U, NULL);
    const char *saved_mode = vr_db_result_value(row, 0U, 2U, NULL);
    if (!same_fence(saved_fence, upload->fence, 64U) ||
        (strcmp(vr_db_result_value(row, 0U, 1U, NULL), "running") != 0 &&
         strcmp(vr_db_result_value(row, 0U, 1U, NULL), "uploading") != 0) ||
        strcmp(vr_db_result_value(row, 0U, 4U, NULL), "t") != 0) {
        status = 409;
        upload_set_detail(detail, "conflict: remote render fence or lease expired");
        goto done;
    }
    if (strcmp(saved_mode, upload->mode) != 0 ||
        strcmp(vr_db_result_value(row, 0U, 3U, NULL), "t") != 0 ||
        strcmp(vr_db_result_value(row, 0U, 4U, NULL), "t") != 0) {
        status = 409;
        upload_set_detail(detail, vr_db_result_value(row, 0U, 3U, NULL)[0] == 'f'
            ? "conflict: render output already registered"
            : "conflict: render execution changed during upload");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction,
            "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
            "VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') "
            "ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST(storage_objects.retain_until,now()+interval '2 days') "
            "WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=$2 AND storage_objects.size_bytes=$3::bigint "
            "RETURNING storage_key", 3,
            (const char *const[]){upload->storage_key, upload->digest_hex, size_text}, &row, &error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        status = 409;
        upload_set_detail(detail, "conflict: render output storage evidence changed");
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (renameat(upload->directory_fd, upload->temp_name,
                 upload->directory_fd, upload->dest_name) != 0) goto done;
    upload->temp_exists = false;
    if (!vr_artifact_sync(upload->directory_fd)) goto done;
    if (!vr_db_transaction_query(transaction,
            "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) "
            "VALUES($1,'workflow',$2::uuid,$3) ON CONFLICT DO NOTHING", 3,
            (const char *const[]){upload->storage_key, upload->workflow_id, upload->kind},
            &row, &error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction,
            "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
            "VALUES(gen_random_uuid(),$1::uuid,$2::asset_kind,$3,$4,$5::bigint) RETURNING id::text",
            5, (const char *const[]){upload->task_id, upload->kind, upload->storage_key,
                                     upload->digest_hex, size_text}, &row, &error)) goto done;
    char asset_id[37];
    if (!copy_db_text(row, 0U, asset_id, sizeof(asset_id))) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction,
            "UPDATE vr2_render_executions SET uploaded_asset_id=$1::uuid,state='uploading',updated_at=now() "
            "WHERE id=$2::uuid", 2,
            (const char *const[]){asset_id, upload->execution_id}, &row, &error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (vr_artifact_commit(&transaction, asset_id, upload->storage_key, &error) !=
        VR_ARTIFACT_COMMITTED) {
        /* This final path is shared by retries for the same execution. Never
         * unlink it after releasing the DB row lock. */
        goto done;
    }
    if (!vr_db_query_params(upload->db,
            "SELECT jsonb_build_object('id',id,'task_id',task_id,'kind',kind::text,"
            "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,"
            "'duration_ms',duration_ms,'created_at',created_at)::text FROM assets WHERE id=$1::uuid",
            1, (const char *const[]){asset_id}, &row, &error) ||
        vr_db_result_rows(row) != 1U) goto done;
    size_t response_size = 0U;
    const char *response_text = vr_db_result_value(row, 0U, 0U, &response_size);
    if (response_text == NULL) goto done;
    *response = malloc(response_size + 1U);
    if (*response == NULL) goto done;
    memcpy(*response, response_text, response_size);
    (*response)[response_size] = '\0';
    *response_length = response_size;
    status = 200;
    *detail = NULL;
done:
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(row);
    if (status != 200 && *detail == NULL) upload_set_detail(detail, DETAIL_INTERNAL);
    return status;
}

void vr_worker_output_upload_abort(vr_worker_output_upload *upload) {
    if (upload == NULL) return;
    if (upload->file_fd >= 0) (void)close(upload->file_fd);
    if (upload->temp_exists && upload->directory_fd >= 0)
        (void)unlinkat(upload->directory_fd, upload->temp_name, 0);
    if (upload->directory_fd >= 0) (void)close(upload->directory_fd);
    EVP_MD_CTX_free(upload->digest);
    if (upload->root != NULL) free(upload->root);
    if (upload->ffprobe != NULL) free(upload->ffprobe);
    if (upload->temp_path != NULL) free(upload->temp_path);
    OPENSSL_cleanse(upload, sizeof(*upload));
    free(upload);
}
