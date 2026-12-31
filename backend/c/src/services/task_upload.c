#define _GNU_SOURCE

#include "videoroll/task_upload.h"

#include "videoroll/artifact_commit.h"
#include "videoroll/error_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <openssl/evp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define VR_TASK_VIDEO_MAX_BYTES (80ULL * 1024ULL * 1024ULL * 1024ULL)
#define VR_TASK_COVER_MAX_BYTES (50ULL * 1024ULL * 1024ULL)
#define VR_TASK_UPLOAD_HEADERS 8192U
#define VR_TASK_PROBE_MAX (1024U * 1024U)
#define VR_TASK_COVER_PROBE_MAX (64U * 1024U)
#define VR_TASK_UPLOAD_KEY_MAX 1024U

typedef enum {
    TASK_UPLOAD_COVER = 0,
    TASK_UPLOAD_VIDEO
} task_upload_kind;

typedef enum {
    PARSER_INITIAL = 0,
    PARSER_HEADERS,
    PARSER_DATA,
    PARSER_SUFFIX,
    PARSER_DONE,
    PARSER_BAD
} upload_parser_state;

struct vr_task_upload {
    vr_db_pool *database;
    task_upload_kind kind;
    char *root;
    char *ffmpeg;
    char *ffprobe;
    char task_id[37];
    char file_id[37];
    char extension[5];
    char codec[8];
    char directory_name[37];
    char temporary_name[96];
    char staging_name[96];
    char output_name[96];
    char temporary_path[PATH_MAX];
    char staging_path[PATH_MAX];
    char output_path[PATH_MAX];
    int root_directory;
    int task_directory;
    int file_descriptor;
    bool temporary_exists;
    bool staging_exists;
    bool output_exists;
    vr_artifact_commit_outcome outcome;
    bool file_seen;
    uint64_t file_size;
    uint64_t maximum_size;
    EVP_MD_CTX *digest;
    unsigned char final_digest[EVP_MAX_MD_SIZE];
    unsigned int final_digest_length;
    char digest_hex[65];
    char boundary[72];
    size_t boundary_length;
    char initial[80];
    size_t initial_length;
    size_t initial_offset;
    unsigned char delimiter[76];
    size_t delimiter_length;
    size_t delimiter_prefix[76];
    unsigned char pending[76];
    size_t pending_length;
    char headers[VR_TASK_UPLOAD_HEADERS];
    size_t headers_length;
    upload_parser_state parser_state;
    unsigned char suffix_first;
    size_t suffix_length;
};

static const char detail_internal[] = "internal server error";

static void set_detail(const char **detail, const char *message) {
    if (detail != NULL) *detail = message;
}

static bool valid_uuid(const char *value) {
    if (value == NULL || strlen(value) != 36U) return false;
    for (size_t index = 0U; index < 36U; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (value[index] != '-') return false;
        } else if (!isxdigit((unsigned char)value[index])) {
            return false;
        }
    }
    return true;
}

static void canonical_uuid(char output[37], const char *input) {
    memcpy(output, input, 37U);
    for (size_t index = 0U; index < 36U; ++index) {
        if (output[index] >= 'A' && output[index] <= 'F')
            output[index] = (char)(output[index] + ('a' - 'A'));
    }
}

static bool make_uuid(char output[37]) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) return false;
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    size_t cursor = 0U;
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

static void hex_digest(const unsigned char digest[32], char output[65]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t index = 0U; index < 32U; ++index) {
        output[index * 2U] = digits[digest[index] >> 4U];
        output[index * 2U + 1U] = digits[digest[index] & 0x0fU];
    }
    output[64] = '\0';
}

static int directory_open_or_create(int parent, const char *name) {
    struct stat status;
    if (mkdirat(parent, name, 0777) != 0 && errno != EEXIST) return -1;
    int descriptor = openat(parent, name,
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) return -1;
    if (fstat(descriptor, &status) != 0 || !S_ISDIR(status.st_mode)) {
        (void)close(descriptor);
        errno = ENOTDIR;
        return -1;
    }
    /* EEXIST may be a competing upload's not-yet-durable mkdir. */
    if (!vr_artifact_sync(parent)) {
        const int cause = errno;
        (void)close(descriptor);
        errno = cause;
        return -1;
    }
    return descriptor;
}

static bool uuid_paths(vr_task_upload *upload) {
    const int temporary_length = snprintf(upload->temporary_path,
        sizeof(upload->temporary_path), "%s/v2/artifacts/%s/%s",
        upload->root, upload->task_id, upload->temporary_name);
    if (temporary_length < 0 || (size_t)temporary_length >= sizeof(upload->temporary_path))
        return false;
    if (upload->staging_name[0] != '\0') {
        const int staging_length = snprintf(upload->staging_path,
            sizeof(upload->staging_path), "%s/v2/artifacts/%s/%s",
            upload->root, upload->task_id, upload->staging_name);
        if (staging_length < 0 || (size_t)staging_length >= sizeof(upload->staging_path))
            return false;
    }
    if (upload->output_name[0] != '\0') {
        const int output_length = snprintf(upload->output_path,
            sizeof(upload->output_path), "%s/v2/artifacts/%s/%s",
            upload->root, upload->task_id, upload->output_name);
        if (output_length < 0 || (size_t)output_length >= sizeof(upload->output_path))
            return false;
    }
    return true;
}

static bool parse_boundary(vr_task_upload *upload, const char *content_type) {
    if (content_type == NULL || strncasecmp(content_type, "multipart/form-data", 19U) != 0 ||
        (content_type[19] != '\0' && content_type[19] != ';' &&
         !isspace((unsigned char)content_type[19]))) return false;
    const char *cursor = content_type + 19U;
    const char *end = content_type + strlen(content_type);
    while (cursor < end) {
        while (cursor < end && (*cursor == ';' || isspace((unsigned char)*cursor))) ++cursor;
        if ((size_t)(end - cursor) >= 9U && strncasecmp(cursor, "boundary=", 9U) == 0) {
            cursor += 9U;
            const char *value = cursor;
            size_t length = 0U;
            if (cursor < end && *cursor == '"') {
                value = ++cursor;
                const char *closing = memchr(cursor, '"', (size_t)(end - cursor));
                if (closing == NULL) return false;
                length = (size_t)(closing - cursor);
                cursor = closing + 1;
            } else {
                while (cursor < end && *cursor != ';' &&
                       !isspace((unsigned char)*cursor)) ++cursor;
                length = (size_t)(cursor - value);
            }
            if (length == 0U || length > 70U) return false;
            for (size_t index = 0U; index < length; ++index) {
                const unsigned char byte = (unsigned char)value[index];
                if (byte < 0x21U || byte > 0x7eU || byte == '"') return false;
            }
            memcpy(upload->boundary, value, length);
            upload->boundary[length] = '\0';
            upload->boundary_length = length;
            upload->initial[0] = '-';
            upload->initial[1] = '-';
            memcpy(upload->initial + 2U, upload->boundary, length);
            upload->initial[2U + length] = '\r';
            upload->initial[3U + length] = '\n';
            upload->initial_length = length + 4U;
            upload->delimiter[0] = '\r';
            upload->delimiter[1] = '\n';
            upload->delimiter[2] = '-';
            upload->delimiter[3] = '-';
            memcpy(upload->delimiter + 4U, upload->boundary, length);
            upload->delimiter_length = length + 4U;
            upload->delimiter_prefix[0] = 0U;
            for (size_t index = 1U, matched = 0U;
                 index < upload->delimiter_length; ++index) {
                while (matched > 0U && upload->delimiter[index] !=
                       upload->delimiter[matched])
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

static bool copy_parameter(const char *start, const char *end, const char *wanted,
                           char *output, size_t capacity) {
    const char *cursor = start;
    size_t wanted_length = strlen(wanted);
    while (cursor < end) {
        while (cursor < end && (*cursor == ';' || isspace((unsigned char)*cursor))) ++cursor;
        const char *key = cursor;
        while (cursor < end && *cursor != '=' && *cursor != ';') ++cursor;
        const char *key_end = cursor;
        while (key_end > key && isspace((unsigned char)key_end[-1])) --key_end;
        while (key < key_end && isspace((unsigned char)*key)) ++key;
        if (cursor == end || *cursor != '=') {
            while (cursor < end && *cursor != ';') ++cursor;
            continue;
        }
        ++cursor;
        while (cursor < end && isspace((unsigned char)*cursor)) ++cursor;
        const char *value = cursor;
        size_t length = 0U;
        if (cursor < end && *cursor == '"') {
            value = ++cursor;
            while (cursor < end) {
                if (*cursor == '\\' && cursor + 1 < end) {
                    cursor += 2;
                    continue;
                }
                if (*cursor == '"') break;
                ++cursor;
            }
            if (cursor == end) return false;
            length = (size_t)(cursor - value);
            ++cursor;
        } else {
            while (cursor < end && *cursor != ';' &&
                   !isspace((unsigned char)*cursor)) ++cursor;
            length = (size_t)(cursor - value);
        }
        const size_t key_length = (size_t)(key_end - key);
        if (key_length == wanted_length && strncasecmp(key, wanted, wanted_length) == 0) {
            if (length >= capacity || memchr(value, '\0', length) != NULL) return false;
            size_t copied = 0U;
            for (size_t index = 0U; index < length; ++index) {
                if (value[index] == '\\' && index + 1U < length) ++index;
                output[copied++] = value[index];
            }
            output[copied] = '\0';
            return true;
        }
        while (cursor < end && *cursor != ';') ++cursor;
    }
    return false;
}

static bool header_field(vr_task_upload *upload, const char **detail) {
    const char *cursor = upload->headers;
    const char *limit = upload->headers + upload->headers_length;
    char field_name[64] = {0};
    char filename[1024] = {0};
    bool have_disposition = false;
    while (cursor < limit) {
        const char *line_end = cursor;
        while (line_end + 1 < limit &&
               !(line_end[0] == '\r' && line_end[1] == '\n')) ++line_end;
        const size_t line_length = (size_t)(line_end - cursor);
        static const char disposition[] = "Content-Disposition:";
        if (line_length >= sizeof(disposition) - 1U &&
            strncasecmp(cursor, disposition, sizeof(disposition) - 1U) == 0) {
            const char *value = cursor + sizeof(disposition) - 1U;
            const char *value_end = cursor + line_length;
            while (value < value_end && isspace((unsigned char)*value)) ++value;
            if (!copy_parameter(value, value_end, "name", field_name,
                                sizeof(field_name))) return false;
            (void)copy_parameter(value, value_end, "filename", filename,
                                 sizeof(filename));
            have_disposition = true;
        }
        if (line_end + 1 >= limit) break;
        cursor = line_end + 2;
    }
    if (!have_disposition || strcmp(field_name, "file") != 0) {
        *detail = "invalid input: expected multipart field named file";
        return false;
    }
    if (upload->kind == TASK_UPLOAD_VIDEO) {
        const char *basename = filename;
        for (const char *scan = filename; *scan != '\0'; ++scan)
            if (*scan == '/' || *scan == '\\') basename = scan + 1;
        const char *dot = strrchr(basename, '.');
        const char *extension = dot == NULL ? basename : dot + 1;
        const size_t length = strlen(extension);
        if (length == 0U || length >= sizeof(upload->extension)) return false;
        for (size_t index = 0U; index < length; ++index) {
            unsigned char byte = (unsigned char)extension[index];
            if (byte >= 'A' && byte <= 'Z') byte = (unsigned char)(byte + ('a' - 'A'));
            upload->extension[index] = (char)byte;
        }
        upload->extension[length] = '\0';
        if (strcmp(upload->extension, "mp4") != 0 &&
            strcmp(upload->extension, "webm") != 0 &&
            strcmp(upload->extension, "mkv") != 0 &&
            strcmp(upload->extension, "mov") != 0) {
            *detail = "invalid input: unsupported local video extension";
            return false;
        }
        (void)snprintf(upload->output_name, sizeof(upload->output_name),
                       "%s.%s", upload->file_id, upload->extension);
        if (!uuid_paths(upload)) return false;
    }
    upload->file_seen = true;
    upload->headers_length = 0U;
    upload->parser_state = PARSER_DATA;
    return true;
}

static bool sink_file_data(vr_task_upload *upload, const unsigned char *data,
                           size_t length, const char **detail, int *status) {
    if (length == 0U) return true;
    if ((uint64_t)length > upload->maximum_size - upload->file_size) {
        *status = upload->kind == TASK_UPLOAD_COVER ? 413 : 400;
        *detail = upload->kind == TASK_UPLOAD_COVER
            ? "payload too large: cover image upload is too large"
            : "invalid input: local video exceeds maximum supported size";
        return false;
    }
    size_t offset = 0U;
    while (offset < length) {
        ssize_t written = write(upload->file_descriptor, data + offset, length - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            *status = 500;
            *detail = detail_internal;
            return false;
        }
        offset += (size_t)written;
    }
    if (EVP_DigestUpdate(upload->digest, data, length) != 1) {
        *status = 500;
        *detail = detail_internal;
        return false;
    }
    upload->file_size += (uint64_t)length;
    return true;
}

static bool feed_data_byte(vr_task_upload *upload, unsigned char byte,
                           const char **detail, int *status) {
    while (upload->pending_length > 0U &&
           byte != upload->delimiter[upload->pending_length]) {
        const size_t fallback = upload->delimiter_prefix[upload->pending_length - 1U];
        const size_t emit = upload->pending_length - fallback;
        if (!sink_file_data(upload, upload->pending, emit, detail, status)) return false;
        if (fallback > 0U) memmove(upload->pending, upload->pending + emit, fallback);
        upload->pending_length = fallback;
    }
    if (byte == upload->delimiter[upload->pending_length]) {
        upload->pending[upload->pending_length++] = byte;
        if (upload->pending_length == upload->delimiter_length) {
            upload->pending_length = 0U;
            upload->parser_state = PARSER_SUFFIX;
            upload->suffix_length = 0U;
        }
        return true;
    }
    return sink_file_data(upload, &byte, 1U, detail, status);
}

static int scalar_exists(vr_db_pool *database, const char *sql, const char *id,
                         bool *exists) {
    vr_db_result *result = NULL;
    vr_error error;
    vr_error_clear(&error);
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){id},
                            &result, &error)) return 500;
    const char *value = vr_db_result_value(result, 0U, 0U, NULL);
    if (vr_db_result_rows(result) != 1U || value == NULL) {
        vr_db_result_free(result);
        return 500;
    }
    *exists = strcmp(value, "t") == 0;
    vr_db_result_free(result);
    return 200;
}

static int task_preflight(vr_task_upload *upload, const char **detail) {
    static const char cover_task[] =
        "SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND "
        "(t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))";
    static const char video_owner[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust')";
    static const char source_type[] =
        "SELECT source_type::text FROM tasks WHERE id=$1::uuid";
    bool found = false;
    vr_db_result *result = NULL;
    vr_error error;
    vr_error_clear(&error);
    int status = scalar_exists(upload->database,
        upload->kind == TASK_UPLOAD_COVER ? cover_task : video_owner,
        upload->task_id, &found);
    if (status != 200) {
        *detail = detail_internal;
        return status;
    }
    if (!found) {
        *detail = upload->kind == TASK_UPLOAD_COVER
            ? "resource not found: V2 task not found"
            : "resource not found: V2 manual-upload task not found";
        return 404;
    }
    if (upload->kind == TASK_UPLOAD_VIDEO) {
        if (!vr_db_query_params(upload->database, source_type, 1,
                (const char *const[]){upload->task_id}, &result, &error)) {
            *detail = detail_internal;
            return 500;
        }
        const char *source = vr_db_result_rows(result) == 1U
            ? vr_db_result_value(result, 0U, 0U, NULL) : NULL;
        const bool local = source != NULL && strcmp(source, "local") == 0;
        vr_db_result_free(result);
        if (!local) {
            *detail = "invalid input: manual video upload requires a local V2 task";
            return 400;
        }
    }
    return 200;
}

static bool open_upload_paths(vr_task_upload *upload) {
    char *canonical = realpath(upload->root, NULL);
    if (canonical == NULL) return false;
    free(upload->root);
    upload->root = canonical;
    upload->root_directory = open(upload->root,
        O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (upload->root_directory < 0) return false;
    int v2 = directory_open_or_create(upload->root_directory, "v2");
    if (v2 < 0) return false;
    int artifacts = directory_open_or_create(v2, "artifacts");
    (void)close(v2);
    if (artifacts < 0) return false;
    upload->task_directory = directory_open_or_create(artifacts, upload->task_id);
    (void)close(artifacts);
    if (upload->task_directory < 0) return false;
    if (upload->kind == TASK_UPLOAD_VIDEO) {
        (void)snprintf(upload->temporary_name, sizeof(upload->temporary_name),
                       "%s.vr2-upload.partial", upload->file_id);
    } else {
        (void)snprintf(upload->temporary_name, sizeof(upload->temporary_name),
                       "%s.cover-uploading", upload->file_id);
    }
    if (!uuid_paths(upload)) return false;
    upload->file_descriptor = openat(upload->task_directory, upload->temporary_name,
        O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (upload->file_descriptor < 0) return false;
    upload->temporary_exists = true;
    if (flock(upload->file_descriptor, LOCK_EX | LOCK_NB) != 0) {
        if (upload->kind == TASK_UPLOAD_VIDEO) upload->temporary_exists = false;
        return false;
    }
    upload->digest = EVP_MD_CTX_new();
    if (upload->digest == NULL || EVP_DigestInit_ex(upload->digest, EVP_sha256(), NULL) != 1)
        return false;
    return true;
}

int vr_task_upload_begin(vr_db_pool *database, const char *storage_root,
                         const char *ffmpeg_binary, const char *ffprobe_binary,
                         const char *task_id, const char *kind,
                         const char *content_type, vr_task_upload **output,
                         const char **detail) {
    vr_task_upload *upload = NULL;
    int status = 500;
    if (output != NULL) *output = NULL;
    set_detail(detail, detail_internal);
    if (database == NULL || storage_root == NULL || task_id == NULL ||
        output == NULL || detail == NULL || !valid_uuid(task_id)) {
        set_detail(detail, "invalid input: invalid task UUID");
        return 400;
    }
    if (kind == NULL || (strcmp(kind, "cover") != 0 && strcmp(kind, "video") != 0)) {
        set_detail(detail, "invalid input: invalid upload kind");
        return 400;
    }
    upload = calloc(1U, sizeof(*upload));
    if (upload == NULL) return 500;
    upload->database = database;
    upload->root_directory = -1;
    upload->task_directory = -1;
    upload->file_descriptor = -1;
    upload->kind = strcmp(kind, "cover") == 0 ? TASK_UPLOAD_COVER : TASK_UPLOAD_VIDEO;
    upload->maximum_size = upload->kind == TASK_UPLOAD_COVER
        ? VR_TASK_COVER_MAX_BYTES : VR_TASK_VIDEO_MAX_BYTES;
    canonical_uuid(upload->task_id, task_id);
    upload->root = strdup(storage_root);
    upload->ffmpeg = strdup(ffmpeg_binary == NULL ? "ffmpeg" : ffmpeg_binary);
    upload->ffprobe = strdup(ffprobe_binary == NULL ? "ffprobe" : ffprobe_binary);
    upload->parser_state = PARSER_INITIAL;
    if (upload->root == NULL || upload->ffmpeg == NULL || upload->ffprobe == NULL ||
        !make_uuid(upload->file_id)) goto done;
    if (!parse_boundary(upload, content_type)) {
        set_detail(detail, "invalid input: invalid multipart form");
        status = 400;
        goto done;
    }
    status = task_preflight(upload, detail);
    if (status != 200) goto done;
    if (!open_upload_paths(upload)) {
        set_detail(detail, errno == ELOOP
            ? "invalid input: symbolic link in storage path" : detail_internal);
        status = errno == ELOOP ? 400 : 500;
        goto done;
    }
    *output = upload;
    set_detail(detail, NULL);
    return 200;
done:
    vr_task_upload_abort(upload);
    return status;
}

int vr_task_upload_feed(vr_task_upload *upload, const void *data, size_t length,
                        const char **detail) {
    const unsigned char *bytes = data;
    set_detail(detail, detail_internal);
    if (upload == NULL || detail == NULL || (data == NULL && length != 0U)) return 500;
    int status = 400;
    for (size_t index = 0U; index < length; ++index) {
        const unsigned char byte = bytes[index];
        switch (upload->parser_state) {
            case PARSER_INITIAL:
                if (upload->initial_offset >= upload->initial_length ||
                    byte != (unsigned char)upload->initial[upload->initial_offset++]) {
                    set_detail(detail, "invalid input: invalid multipart form");
                    upload->parser_state = PARSER_BAD;
                    return 400;
                }
                if (upload->initial_offset == upload->initial_length) {
                    upload->parser_state = PARSER_HEADERS;
                    upload->headers_length = 0U;
                }
                break;
            case PARSER_HEADERS:
                if (upload->headers_length >= sizeof(upload->headers) - 1U) {
                    set_detail(detail, "invalid input: invalid multipart form");
                    upload->parser_state = PARSER_BAD;
                    return 400;
                }
                upload->headers[upload->headers_length++] = (char)byte;
                upload->headers[upload->headers_length] = '\0';
                if (upload->headers_length >= 4U &&
                    memcmp(upload->headers + upload->headers_length - 4U,
                           "\r\n\r\n", 4U) == 0) {
                    upload->headers_length -= 4U;
                    upload->headers[upload->headers_length] = '\0';
                    const char *field_detail = NULL;
                    if (!header_field(upload, &field_detail)) {
                        set_detail(detail, field_detail == NULL
                            ? "invalid input: malformed multipart form" : field_detail);
                        upload->parser_state = PARSER_BAD;
                        return 400;
                    }
                }
                break;
            case PARSER_DATA:
                if (!feed_data_byte(upload, byte, detail, &status)) {
                    upload->parser_state = PARSER_BAD;
                    return status;
                }
                break;
            case PARSER_SUFFIX:
                if (upload->suffix_length == 0U) {
                    upload->suffix_first = byte;
                    upload->suffix_length = 1U;
                } else {
                    const bool final = upload->suffix_first == '-' && byte == '-';
                    const bool next = upload->suffix_first == '\r' && byte == '\n';
                    if (!final && !next) {
                        set_detail(detail, "invalid input: invalid multipart form");
                        upload->parser_state = PARSER_BAD;
                        return 400;
                    }
                    upload->parser_state = PARSER_DONE;
                }
                break;
            case PARSER_DONE:
                break;
            case PARSER_BAD:
            default:
                set_detail(detail, "invalid input: invalid multipart form");
                return 400;
        }
    }
    set_detail(detail, NULL);
    return 200;
}

static int run_capture(char *const arguments[], size_t maximum_output,
                       unsigned int timeout_seconds, char **output,
                       size_t *output_length) {
    int pipes[2] = {-1, -1};
    int child_status = 0;
    pid_t child;
    bool too_large = false;
    size_t used = 0U;
    char *buffer = NULL;
    int result = -1;
    *output = NULL;
    *output_length = 0U;
    buffer = malloc(maximum_output + 1U);
    if (buffer == NULL || pipe(pipes) != 0) goto done;
    child = fork();
    if (child < 0) goto done;
    if (child == 0) {
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        (void)close(pipes[0]);
        if (null >= 0) {
            (void)dup2(null, STDIN_FILENO);
            (void)dup2(null, STDERR_FILENO);
            (void)close(null);
        }
        if (dup2(pipes[1], STDOUT_FILENO) < 0) _exit(126);
        (void)close(pipes[1]);
        alarm(timeout_seconds);
        execvp(arguments[0], arguments);
        _exit(127);
    }
    (void)close(pipes[1]);
    pipes[1] = -1;
    for (;;) {
        unsigned char scratch[8192];
        ssize_t count = read(pipes[0], scratch, sizeof(scratch));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) break;
        if (count == 0) {
            result = 1;
            break;
        }
        if ((size_t)count > maximum_output - used) {
            too_large = true;
            continue;
        }
        memcpy(buffer + used, scratch, (size_t)count);
        used += (size_t)count;
    }
    (void)close(pipes[0]);
    pipes[0] = -1;
    pid_t waited;
    do {
        waited = waitpid(child, &child_status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child) goto done;
    if (WIFSIGNALED(child_status) && WTERMSIG(child_status) == SIGALRM) {
        result = 2;
    } else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0 || too_large ||
               used == 0U) {
        result = too_large ? 3 : 1;
    } else {
        buffer[used] = '\0';
        *output = buffer;
        *output_length = used;
        buffer = NULL;
        result = 0;
    }
done:
    if (pipes[0] >= 0) (void)close(pipes[0]);
    if (pipes[1] >= 0) (void)close(pipes[1]);
    free(buffer);
    return result;
}

static int run_quiet(char *const arguments[], unsigned int timeout_seconds) {
    pid_t child = fork();
    int status = 0;
    pid_t waited;
    if (child < 0) return -1;
    if (child == 0) {
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) {
            (void)dup2(null, STDIN_FILENO);
            (void)dup2(null, STDOUT_FILENO);
            (void)dup2(null, STDERR_FILENO);
            (void)close(null);
        }
        alarm(timeout_seconds);
        execvp(arguments[0], arguments);
        _exit(127);
    }
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child) return -1;
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) return 2;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
}

static int probe_video(vr_task_upload *upload, const char **detail) {
    char *arguments[] = {
        upload->ffprobe, "-v", "error", "-show_entries",
        "format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate",
        "-of", "json", upload->temporary_path, NULL
    };
    char *output = NULL;
    size_t output_length = 0U;
    const int process = run_capture(arguments, VR_TASK_PROBE_MAX, 60U,
                                    &output, &output_length);
    if (process == 2) {
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    if (process < 0) {
        *detail = detail_internal;
        return 500;
    }
    if (process != 0) {
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    vr_error error;
    vr_json_document *document = NULL;
    vr_error_clear(&error);
    if (!vr_json_parse(output, output_length, VR_TASK_PROBE_MAX, &document, &error) ||
        !vr_json_root_is_object(document)) {
        free(output);
        vr_json_document_free(document);
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    free(output);
    vr_json_value root = vr_json_root_value(document);
    vr_json_value format = vr_json_object_get_value(document, root, "format");
    vr_json_value streams = vr_json_object_get_value(document, root, "streams");
    vr_json_value duration_value = vr_json_object_get_value(document, format, "duration");
    const char *duration_text = NULL;
    size_t duration_length = 0U;
    bool has_video = false;
    char duration_buffer[64];
    char *end = NULL;
    double duration = 0.0;
    if (vr_json_value_is_array(document, streams)) {
        for (size_t index = 0U; index < vr_json_value_size(document, streams); ++index) {
            vr_json_value stream = vr_json_array_get_value(document, streams, index);
            const char *type = NULL;
            size_t type_length = 0U;
            if (vr_json_value_is_string(document,
                    vr_json_object_get_value(document, stream, "codec_type"),
                    &type, &type_length) && type_length == 5U &&
                memcmp(type, "video", 5U) == 0) has_video = true;
        }
    }
    if (vr_json_value_is_string(document, duration_value, &duration_text, &duration_length) &&
        duration_length > 0U && duration_length < sizeof(duration_buffer)) {
        memcpy(duration_buffer, duration_text, duration_length);
        duration_buffer[duration_length] = '\0';
        errno = 0;
        duration = strtod(duration_buffer, &end);
    }
    const bool valid = has_video && end != NULL && end != duration_buffer && *end == '\0' &&
        errno == 0 && isfinite(duration) && duration >= 0.1;
    vr_json_document_free(document);
    if (!valid) {
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    return 200;
}

static int cover_probe(vr_task_upload *upload, const char **detail) {
    char *arguments[] = {
        upload->ffprobe, "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height,codec_name", "-of", "json",
        upload->temporary_path, NULL
    };
    char *output = NULL;
    size_t output_length = 0U;
    const int process = run_capture(arguments, VR_TASK_COVER_PROBE_MAX, 15U,
                                    &output, &output_length);
    if (process == 2) {
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    if (process < 0) {
        *detail = detail_internal;
        return 500;
    }
    if (process != 0) {
        *detail = "invalid input: invalid cover image";
        return 400;
    }
    vr_error error;
    vr_json_document *document = NULL;
    vr_error_clear(&error);
    if (!vr_json_parse(output, output_length, VR_TASK_COVER_PROBE_MAX,
                       &document, &error) || !vr_json_root_is_object(document)) {
        free(output);
        vr_json_document_free(document);
        *detail = "invalid input: invalid cover image metadata";
        return 400;
    }
    free(output);
    vr_json_value streams = vr_json_object_get_value(document,
        vr_json_root_value(document), "streams");
    if (!vr_json_value_is_array(document, streams) ||
        vr_json_value_size(document, streams) == 0U) {
        vr_json_document_free(document);
        *detail = "invalid input: cover image stream missing";
        return 400;
    }
    vr_json_value stream = vr_json_array_get_value(document, streams, 0U);
    uint64_t width = 0U;
    uint64_t height = 0U;
    const char *codec_name = NULL;
    size_t codec_length = 0U;
    const bool have_width = vr_json_value_u64(document,
        vr_json_object_get_value(document, stream, "width"), &width);
    const bool have_height = vr_json_value_u64(document,
        vr_json_object_get_value(document, stream, "height"), &height);
    const bool have_codec = vr_json_value_is_string(document,
        vr_json_object_get_value(document, stream, "codec_name"),
        &codec_name, &codec_length);
    if (!have_width || !have_height || !have_codec || width == 0U || height == 0U) {
        vr_json_document_free(document);
        *detail = "invalid input: cover image stream missing";
        return 400;
    }
    if (width > 8192U || height > 8192U || width * height > 16000000U) {
        vr_json_document_free(document);
        *detail = "payload too large: cover image dimensions are too large";
        return 413;
    }
    const char *expected = strcmp(upload->codec, "mjpeg") == 0 ? "mjpeg" :
                           strcmp(upload->codec, "png") == 0 ? "png" : "webp";
    const bool matches = strlen(expected) == codec_length &&
                         memcmp(codec_name, expected, codec_length) == 0;
    vr_json_document_free(document);
    if (!matches) {
        *detail = "invalid input: cover must decode as JPEG, PNG, or WebP";
        return 400;
    }
    return 200;
}

static bool detect_cover(vr_task_upload *upload) {
    unsigned char header[12];
    int input = openat(upload->task_directory, upload->temporary_name,
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (input < 0) return false;
    const ssize_t count = pread(input, header, sizeof(header), 0);
    (void)close(input);
    if (count >= 3 && header[0] == 0xffU && header[1] == 0xd8U && header[2] == 0xffU) {
        memcpy(upload->extension, "jpg", 4U);
        memcpy(upload->codec, "mjpeg", 6U);
        return true;
    }
    static const unsigned char png_header[] = {137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};
    if (count >= 8 && memcmp(header, png_header, sizeof(png_header)) == 0) {
        memcpy(upload->extension, "png", 4U);
        memcpy(upload->codec, "png", 4U);
        return true;
    }
    if (count >= 12 && memcmp(header, "RIFF", 4U) == 0 &&
        memcmp(header + 8U, "WEBP", 4U) == 0) {
        memcpy(upload->extension, "webp", 5U);
        memcpy(upload->codec, "libwebp", 8U);
        return true;
    }
    return false;
}

static int canonicalize_cover(vr_task_upload *upload, const char **detail) {
    char *arguments[32];
    size_t cursor = 0U;
    arguments[cursor++] = upload->ffmpeg;
    arguments[cursor++] = "-hide_banner";
    arguments[cursor++] = "-v";
    arguments[cursor++] = "error";
    arguments[cursor++] = "-nostdin";
    arguments[cursor++] = "-threads";
    arguments[cursor++] = "1";
    arguments[cursor++] = "-i";
    arguments[cursor++] = upload->temporary_path;
    arguments[cursor++] = "-map";
    arguments[cursor++] = "0:v:0";
    arguments[cursor++] = "-frames:v";
    arguments[cursor++] = "1";
    arguments[cursor++] = "-an";
    arguments[cursor++] = "-sn";
    arguments[cursor++] = "-dn";
    if (strcmp(upload->codec, "mjpeg") == 0) {
        arguments[cursor++] = "-pix_fmt";
        arguments[cursor++] = "yuvj420p";
        arguments[cursor++] = "-q:v";
        arguments[cursor++] = "2";
    } else if (strcmp(upload->codec, "png") == 0) {
        arguments[cursor++] = "-pix_fmt";
        arguments[cursor++] = "rgba";
    } else {
        arguments[cursor++] = "-lossless";
        arguments[cursor++] = "1";
    }
    arguments[cursor++] = "-c:v";
    arguments[cursor++] = upload->codec;
    arguments[cursor++] = "-f";
    arguments[cursor++] = "image2";
    arguments[cursor++] = "-update";
    arguments[cursor++] = "1";
    arguments[cursor++] = upload->staging_path;
    arguments[cursor] = NULL;
    upload->staging_exists = true;
    const int result = run_quiet(arguments, 65U);
    if (result == 2) {
        *detail = "upstream temporarily unavailable";
        return 502;
    }
    if (result < 0) {
        *detail = detail_internal;
        return 500;
    }
    if (result != 0) {
        *detail = "invalid input: invalid cover image or unavailable encoder";
        return 400;
    }
    struct stat metadata;
    if (fstatat(upload->task_directory, upload->staging_name,
                &metadata, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(metadata.st_mode)) {
        *detail = detail_internal;
        return 500;
    }
    upload->staging_exists = true;
    if (metadata.st_size <= 0 || (uint64_t)metadata.st_size > VR_TASK_COVER_MAX_BYTES) {
        *detail = "payload too large: canonical cover exceeds size limit";
        return 413;
    }
    return 200;
}

static bool database_command(vr_db_transaction *transaction, const char *sql,
                             int parameter_count, const char *const parameters[],
                             vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, error)) return false;
    vr_db_result_free(result);
    return true;
}

static bool response_asset(vr_db_pool *database, const char *file_id,
                           char **response, size_t *response_length,
                           vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('id',id,'task_id',task_id,'kind',kind::text,"
        "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,"
        "'duration_ms',duration_ms,'created_at',created_at)::text "
        "FROM assets WHERE id=$1::uuid";
    vr_db_result *result = NULL;
    *response = NULL;
    *response_length = 0U;
    if (!vr_db_query_params(database, sql, 1,
            (const char *const[]){file_id}, &result, error)) return false;
    if (vr_db_result_rows(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "uploaded asset is unavailable");
        return false;
    }
    size_t length = 0U;
    const char *value = vr_db_result_value(result, 0U, 0U, &length);
    char *copy = value == NULL || length > 1024U * 1024U ? NULL : malloc(length + 1U);
    if (copy == NULL) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy uploaded asset");
        return false;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    *response = copy;
    *response_length = length;
    vr_db_result_free(result);
    return true;
}

static int commit_asset(vr_task_upload *upload, const char *key,
                        int64_t bytes, const char *digest,
                        char **response, size_t *response_length,
                        const char **detail) {
    static const char video_task_lock[] =
        "SELECT source_type::text AS source_type,upper(status::text) AS status "
        "FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char cover_task_lock[] =
        "SELECT status::text FROM tasks WHERE id=$1::uuid FOR UPDATE";
    static const char cover_owner[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust')";
#include "asset_upload_ledger_private.h"
    static const char video_update[] =
        "UPDATE tasks SET status='ingested'::task_status,updated_at=now() "
        "WHERE id=$1::uuid AND status='created'::task_status";
    char size_text[32];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_error error;
    int response_status = upload->kind == TASK_UPLOAD_VIDEO ? 201 : 200;
    int status = 500;
    *response = NULL;
    *response_length = 0U;
    (void)snprintf(size_text, sizeof(size_text), "%" PRId64, bytes);
    vr_error_clear(&error);
    if (!vr_db_transaction_begin(upload->database, &transaction, &error)) goto done;
    if (upload->kind == TASK_UPLOAD_VIDEO) {
        if (!vr_db_transaction_query(transaction, video_task_lock, 1,
                (const char *const[]){upload->task_id}, &result, &error)) goto done;
        if (vr_db_result_rows(result) != 1U) {
            vr_error_set(&error, VR_ERROR_INTERNAL, "task disappeared while uploading a video");
            goto done;
        }
        const char *source = vr_db_result_value(result, 0U, 0U, NULL);
        const char *task_status = vr_db_result_value(result, 0U, 1U, NULL);
        if (source == NULL || task_status == NULL) {
            vr_error_set(&error, VR_ERROR_INTERNAL, "task state is unavailable");
            goto done;
        }
        if (strcmp(source, "local") != 0 ||
            (strcmp(task_status, "CREATED") != 0 && strcmp(task_status, "INGESTED") != 0)) {
            status = 409;
            *detail = "conflict: task is no longer accepting a local source";
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
    } else {
        if (!vr_db_transaction_query(transaction, cover_task_lock, 1,
                (const char *const[]){upload->task_id}, &result, &error)) goto done;
        if (vr_db_result_rows(result) == 0U) {
            status = 404;
            *detail = "resource not found: task was removed during cover upload";
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_query(transaction, cover_owner, 1,
                (const char *const[]){upload->task_id}, &result, &error)) goto done;
        const char *owned = vr_db_result_value(result, 0U, 0U, NULL);
        if (vr_db_result_rows(result) != 1U || owned == NULL) {
            vr_error_set(&error, VR_ERROR_INTERNAL, "task ownership is unavailable");
            goto done;
        }
        if (strcmp(owned, "t") != 0) {
            status = 404;
            *detail = "resource not found: V2 task ownership was removed";
            goto done;
        }
        vr_db_result_free(result);
        result = NULL;
    }
    if (!vr_db_transaction_query(transaction, object_sql, 3,
            (const char *const[]){key, digest, size_text}, &result, &error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!database_command(transaction, ref_sql, 3,
            (const char *const[]){key, upload->task_id,
                upload->kind == TASK_UPLOAD_VIDEO ? "video_raw" : "cover_image"},
            &error) ||
        !database_command(transaction, asset_sql, 6,
            (const char *const[]){upload->file_id, upload->task_id,
                upload->kind == TASK_UPLOAD_VIDEO ? "video_raw" : "cover_image",
                key, digest, size_text}, &error)) goto done;
    if (upload->kind == TASK_UPLOAD_VIDEO &&
        !database_command(transaction, video_update, 1,
                          (const char *const[]){upload->task_id}, &error)) goto done;
    upload->outcome = vr_artifact_commit(&transaction, upload->file_id, key, &error);
    if (upload->outcome != VR_ARTIFACT_COMMITTED) goto done;
    if (!response_asset(upload->database, upload->file_id,
                        response, response_length, &error)) goto done;
    *detail = NULL;
    status = response_status;
done:
    vr_db_result_free(result);
    /* Never advertise retry for a lost COMMIT reply or failed post-commit
     * response read. Only an open, confirmed rolled-back write is replayable. */
    if (transaction != NULL && vr_db_transaction_rollback_checked(transaction) &&
        status == 500 && upload->outcome == VR_ARTIFACT_ABORTED &&
        vr_error_is_database_failure(&error) && vr_error_is_retryable(&error)) {
        *detail = "service unavailable: upload database temporarily busy";
        return 503;
    }
    if (status == 500) *detail = detail_internal;
    return status;
}

static bool close_upload_file(vr_task_upload *upload) {
    int fd = upload->file_descriptor;
    upload->file_descriptor = -1;
    return close(fd) == 0;
}

/* The collector recognizes only this flock-protected temporary namespace. */
static bool same_video_partial(const vr_task_upload *upload) {
    struct stat held, named;
    return upload->file_descriptor >= 0 && fstat(upload->file_descriptor, &held) == 0 &&
        S_ISREG(held.st_mode) && held.st_nlink == 1 &&
        fstatat(upload->task_directory, upload->temporary_name, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
        held.st_dev == named.st_dev && held.st_ino == named.st_ino;
}

int vr_task_upload_finish(vr_task_upload *upload, char **response,
                          size_t *response_length, const char **detail) {
    int status = 500;
    set_detail(detail, detail_internal);
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (upload == NULL || response == NULL || response_length == NULL || detail == NULL)
        return 500;
    if (upload->parser_state != PARSER_DONE || !upload->file_seen) {
        set_detail(detail, upload->file_seen
            ? (upload->kind == TASK_UPLOAD_COVER
                ? "invalid input: malformed cover multipart"
                : "invalid input: malformed multipart video upload")
            : "invalid input: upload requires a file field");
        return 400;
    }
    if (upload->file_size == 0U) {
        set_detail(detail, upload->kind == TASK_UPLOAD_VIDEO
            ? "invalid input: empty local video" : "invalid input: cover image is empty");
        return 400;
    }
    if (!vr_artifact_sync(upload->file_descriptor)) return 500;
    if (upload->kind == TASK_UPLOAD_COVER && !close_upload_file(upload)) return 500;
    if (EVP_DigestFinal_ex(upload->digest, upload->final_digest,
                           &upload->final_digest_length) != 1 ||
        upload->final_digest_length != 32U) return 500;
    if (upload->kind == TASK_UPLOAD_VIDEO) {
        status = probe_video(upload, detail);
        if (status != 200) return status;
        /* Preserve the original exclusive flock through probe and rename. */
        if (!same_video_partial(upload)) return 500;
        if (renameat(upload->task_directory, upload->temporary_name,
                     upload->task_directory, upload->output_name) != 0) return 500;
        upload->temporary_exists = false;
        upload->output_exists = true;
        if (!vr_artifact_sync(upload->task_directory) || !close_upload_file(upload)) return 500;
        hex_digest(upload->final_digest, upload->digest_hex);
        char key[VR_TASK_UPLOAD_KEY_MAX + 1U];
        const int key_length = snprintf(key, sizeof(key), "v2/artifacts/%s/%s",
                                        upload->task_id, upload->output_name);
        if (key_length < 0 || (size_t)key_length >= sizeof(key)) return 500;
        status = commit_asset(upload, key, (int64_t)upload->file_size,
                              upload->digest_hex, response, response_length, detail);
        return status;
    }
    if (!detect_cover(upload)) {
        set_detail(detail, "invalid input: cover must decode as JPEG, PNG, or WebP");
        return 400;
    }
    (void)snprintf(upload->output_name, sizeof(upload->output_name),
                   "%s.%s", upload->file_id, upload->extension);
    (void)snprintf(upload->staging_name, sizeof(upload->staging_name),
                   "%s.canonical.%s", upload->file_id, upload->extension);
    if (!uuid_paths(upload)) return 500;
    status = cover_probe(upload, detail);
    if (status != 200) return status;
    status = canonicalize_cover(upload, detail);
    if (status != 200) return status;
    int output_fd = openat(upload->task_directory, upload->staging_name,
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (output_fd < 0) return 500;
    upload->staging_exists = true;
    char output_digest[65];
    uint64_t output_size = 0U;
    vr_error error;
    vr_error_clear(&error);
    const bool durable = vr_storage_fd_sha256(output_fd, output_digest, &output_size, &error) &&
                         vr_artifact_sync(output_fd);
    if (close(output_fd) != 0 || !durable) return 500;
    if (output_size == 0U || output_size > VR_TASK_COVER_MAX_BYTES) {
        set_detail(detail, "payload too large: canonical cover exceeds size limit");
        return 413;
    }
    if (renameat(upload->task_directory, upload->staging_name,
                 upload->task_directory, upload->output_name) != 0) return 500;
    upload->staging_exists = false;
    upload->output_exists = true;
    if (!vr_artifact_sync(upload->task_directory)) return 500;
    char key[VR_TASK_UPLOAD_KEY_MAX + 1U];
    const int key_length = snprintf(key, sizeof(key), "v2/artifacts/%s/%s",
                                    upload->task_id, upload->output_name);
    if (key_length < 0 || (size_t)key_length >= sizeof(key)) return 500;
    status = commit_asset(upload, key, (int64_t)output_size, output_digest,
                          response, response_length, detail);
    return status;
}

void vr_task_upload_abort(vr_task_upload *upload) {
    if (upload == NULL) return;
    if (upload->task_directory >= 0) {
        if (upload->temporary_exists && (upload->kind == TASK_UPLOAD_COVER || same_video_partial(upload)))
            (void)unlinkat(upload->task_directory, upload->temporary_name, 0);
        if (upload->staging_exists)
            (void)unlinkat(upload->task_directory, upload->staging_name, 0);
        if (upload->output_exists && upload->outcome == VR_ARTIFACT_ABORTED)
            (void)unlinkat(upload->task_directory, upload->output_name, 0);
        (void)close(upload->task_directory);
    }
    if (upload->file_descriptor >= 0) (void)close_upload_file(upload);
    if (upload->root_directory >= 0) (void)close(upload->root_directory);
    EVP_MD_CTX_free(upload->digest);
    vr_crypto_clear(upload->final_digest, sizeof(upload->final_digest));
    free(upload->root);
    free(upload->ffmpeg);
    free(upload->ffprobe);
    free(upload);
}
