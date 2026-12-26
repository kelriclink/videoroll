#define _GNU_SOURCE

#include "videoroll/task_playout.h"

#include "videoroll/storage.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_PLAYOUT_RELATIVE_LIMIT 1024U
#define VR_PLAYOUT_FILENAME_LIMIT 180U
#define VR_PLAYOUT_VIDEO_MAX_BYTES (80ULL * 1024ULL * 1024ULL * 1024ULL)
#define VR_PLAYOUT_TRANSFER_BUFFER (1024U * 1024U)

typedef struct {
    int directory;
    char basename[NAME_MAX + 1U];
} playout_destination;

typedef enum {
    PLAYOUT_TRANSFER_HARDLINK = 0,
    PLAYOUT_TRANSFER_COPY,
    PLAYOUT_TRANSFER_EXISTING
} playout_transfer;

static atomic_uint_fast64_t playout_temp_sequence = ATOMIC_VAR_INIT(1U);

static bool uuid_text(const char *value) {
    size_t index;
    if (value == NULL || strlen(value) != 36U) return false;
    for (index = 0U; index < 36U; ++index) {
        const char byte = value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') return false;
        } else if (!((byte >= '0' && byte <= '9') ||
                     (byte >= 'a' && byte <= 'f') ||
                     (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

static int error_status(const vr_error *error) {
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

static char *result_copy(const vr_db_result *result, size_t row, size_t column,
                         vr_error *error) {
    size_t length = 0U;
    const char *value = vr_db_result_value(result, row, column, &length);
    char *copy;
    if (value == NULL || length > 1024U * 1024U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid playout value");
        return NULL;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy playout value");
        return NULL;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    return copy;
}

static bool query_exists(vr_db_pool *database, vr_db_transaction *transaction,
                         const char *sql, int parameter_count,
                         const char *const parameters[], bool *exists,
                         vr_error *error) {
    vr_db_result *result = NULL;
    const char *value;
    bool okay = false;
    bool queried = transaction == NULL
        ? vr_db_query_params(database, sql, parameter_count, parameters, &result, error)
        : vr_db_transaction_query(transaction, sql, parameter_count,
                                  parameters, &result, error);
    if (!queried) return false;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (vr_db_result_rows(result) == 1U && value != NULL) {
        *exists = strcmp(value, "t") == 0;
        okay = true;
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid playout guard");
    }
    vr_db_result_free(result);
    return okay;
}

static bool query_command(vr_db_transaction *transaction, const char *sql,
                          int parameter_count, const char *const parameters[],
                          vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, parameter_count,
                                 parameters, &result, error)) return false;
    vr_db_result_free(result);
    return true;
}

static bool pool_command(vr_db_pool *database, const char *sql,
                         int parameter_count, const char *const parameters[],
                         vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_query_params(database, sql, parameter_count, parameters, &result, error))
        return false;
    vr_db_result_free(result);
    return true;
}

static bool query_response(vr_db_pool *database, const char *link_id,
                           char **response, vr_error *error) {
    static const char sql[] =
        "SELECT jsonb_build_object('id',id,'task_id',task_id,'asset_id',asset_id,"
        " 'status',status,'ffplayout_channel_id',ffplayout_channel_id,"
        " 'playout_path',relative_media_path,'relative_media_path',relative_media_path,"
        " 'transfer_mode',transfer_mode,'source_checksum',source_checksum,"
        " 'created_at',created_at,'updated_at',updated_at)::text "
        "FROM playout_asset_links WHERE id=$1::uuid";
    vr_db_result *result = NULL;
    bool okay = false;
    *response = NULL;
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){link_id},
                            &result, error)) return false;
    if (vr_db_result_rows(result) == 1U)
        *response = result_copy(result, 0U, 0U, error);
    if (*response != NULL) okay = true;
    if (!okay && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_INTERNAL, "playout link is unavailable");
    vr_db_result_free(result);
    return okay;
}

static bool relative_valid(const char *relative, vr_error *error) {
    size_t count = 0U;
    const char *cursor;
    if (relative == NULL || !vr_storage_key_valid(relative, strlen(relative))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return false;
    }
    if (strncmp(relative, "VideoRoll/", 10U) != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid historical playout path");
        return false;
    }
    for (cursor = relative; *cursor != '\0'; ++cursor)
        if (*cursor == '/') ++count;
    if (count < 1U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid historical playout path");
        return false;
    }
    return true;
}

static int open_playout_root(const char *configured, char canonical[PATH_MAX],
                             vr_error *error) {
    struct stat before;
    struct stat opened;
    struct stat resolved;
    int descriptor;
    if (configured == NULL || configured[0] == '\0') {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "V2 ffplayout media root is not configured");
        return -1;
    }
    if (lstat(configured, &before) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout root is unavailable");
        return -1;
    }
    if (S_ISLNK(before.st_mode) || !S_ISDIR(before.st_mode)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsafe playout root");
        return -1;
    }
    if (realpath(configured, canonical) == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout root is unavailable");
        return -1;
    }
    descriptor = open(configured, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        vr_error_set(error, errno == ELOOP ? VR_ERROR_INVALID_ARGUMENT : VR_ERROR_INTERNAL,
                     errno == ELOOP ? "unsafe playout root" : "playout root is unavailable");
        return -1;
    }
    if (fstat(descriptor, &opened) != 0 || stat(canonical, &resolved) != 0 ||
        opened.st_dev != resolved.st_dev || opened.st_ino != resolved.st_ino) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsafe playout root");
        return -1;
    }
    return descriptor;
}

static bool open_playout_destination(int root, const char *relative, bool create,
                                     playout_destination *destination,
                                     bool *exists, vr_error *error) {
    char path[VR_PLAYOUT_RELATIVE_LIMIT + 1U];
    size_t length;
    size_t cursor = 0U;
    int directory;
    struct stat status;
    if (!relative_valid(relative, error) || destination == NULL || exists == NULL)
        return false;
    length = strlen(relative);
    if (length > VR_PLAYOUT_RELATIVE_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid historical playout path");
        return false;
    }
    memcpy(path, relative, length + 1U);
    directory = fcntl(root, F_DUPFD_CLOEXEC, 0);
    if (directory < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout directory is unavailable");
        return false;
    }
    while (cursor < length) {
        size_t end = cursor;
        int next;
        while (end < length && path[end] != '/') ++end;
        if (end == length) {
            if (end - cursor > NAME_MAX) {
                (void)close(directory);
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid playout basename");
                return false;
            }
            memcpy(destination->basename, path + cursor, end - cursor);
            destination->basename[end - cursor] = '\0';
            destination->directory = directory;
            if (fstatat(directory, destination->basename, &status,
                        AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISLNK(status.st_mode) || !S_ISREG(status.st_mode)) {
                    (void)close(directory);
                    destination->directory = -1;
                    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                                 "unsafe playout path component");
                    return false;
                }
                *exists = true;
            } else if (errno == ENOENT) {
                *exists = false;
            } else {
                (void)close(directory);
                destination->directory = -1;
                vr_error_set(error, VR_ERROR_INTERNAL, "playout path is unavailable");
                return false;
            }
            return true;
        }
        path[end] = '\0';
        if (fstatat(directory, path + cursor, &status, AT_SYMLINK_NOFOLLOW) != 0) {
            int cause = errno;
            if (cause == ENOENT && create) {
                if (mkdirat(directory, path + cursor, 0777) == 0 || errno == EEXIST) {
                    cause = 0;
                } else {
                    cause = errno;
                }
            }
            if (cause != 0) {
                (void)close(directory);
                vr_error_set(error,
                             cause == ELOOP || cause == ENOTDIR
                                 ? VR_ERROR_INVALID_ARGUMENT : VR_ERROR_INTERNAL,
                             cause == ELOOP || cause == ENOTDIR
                                 ? "unsafe playout directory" : "playout directory is unavailable");
                return false;
            }
        } else if (S_ISLNK(status.st_mode) || !S_ISDIR(status.st_mode)) {
            (void)close(directory);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsafe playout directory");
            return false;
        }
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            const int cause = errno;
            (void)close(directory);
            vr_error_set(error,
                         cause == ELOOP || cause == ENOTDIR
                             ? VR_ERROR_INVALID_ARGUMENT : VR_ERROR_INTERNAL,
                         cause == ELOOP || cause == ENOTDIR
                             ? "unsafe playout directory" : "playout directory is unavailable");
            return false;
        }
        (void)close(directory);
        directory = next;
        cursor = end + 1U;
    }
    (void)close(directory);
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid historical playout path");
    return false;
}

static bool ascii_extension(const char *key, char extension[5], vr_error *error) {
    const char *basename = strrchr(key, '/');
    const char *dot;
    size_t length;
    size_t index;
    basename = basename == NULL ? key : basename + 1;
    dot = strrchr(basename, '.');
    if (dot == NULL || dot == basename || dot[1] == '\0') {
        memcpy(extension, "mp4", 4U);
        return true;
    }
    length = strlen(dot + 1);
    if (length > 4U) {
        memcpy(extension, "mp4", 4U);
        return true;
    }
    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)dot[1U + index];
        if (byte >= 'A' && byte <= 'Z') byte = (unsigned char)(byte + ('a' - 'A'));
        extension[index] = (char)byte;
    }
    extension[length] = '\0';
    if (strcmp(extension, "mp4") != 0 && strcmp(extension, "mkv") != 0 &&
        strcmp(extension, "webm") != 0 && strcmp(extension, "mov") != 0 &&
        strcmp(extension, "m4v") != 0) {
        memcpy(extension, "mp4", 4U);
    }
    (void)error;
    return true;
}

static bool title_is_blank(const char *title, size_t length) {
    const uint8_t *bytes = (const uint8_t *)title;
    int32_t cursor = 0;
    if (title == NULL) return true;
    while ((size_t)cursor < length) {
        UChar32 codepoint;
        U8_NEXT(bytes, cursor, (int32_t)length, codepoint);
        if (codepoint < 0 || !u_isUWhiteSpace(codepoint)) return false;
    }
    return true;
}

static bool safe_filename(const char *title, size_t title_length, const char *key,
                          const char *asset_id, char output[VR_PLAYOUT_FILENAME_LIMIT + 1U],
                          char extension[5], vr_error *error) {
    static const char fallback_prefix[] = "视频-";
    char sanitized[VR_PLAYOUT_FILENAME_LIMIT + 1U];
    char fallback[32];
    const char *source_basename = strrchr(key, '/');
    const char *source_dot;
    const char *chosen_title = title;
    size_t chosen_length = title_length;
    size_t maximum_name;
    size_t written = 0U;
    int32_t cursor = 0;
    bool pending_space = false;
    bool has_content = false;
    const uint8_t *chosen_bytes;
    size_t index;
    if (!ascii_extension(key, extension, error)) return false;
    source_basename = source_basename == NULL ? key : source_basename + 1;
    source_dot = strrchr(source_basename, '.');
    if (source_dot != NULL && source_dot != source_basename) {
        chosen_length = (size_t)(source_dot - source_basename);
    } else {
        chosen_length = strlen(source_basename);
    }
    if (!title_is_blank(title, title_length)) chosen_length = title_length;
    else chosen_title = source_basename;
    chosen_bytes = (const uint8_t *)chosen_title;
    maximum_name = VR_PLAYOUT_FILENAME_LIMIT - strlen(extension) - 1U;
    while ((size_t)cursor < chosen_length && written < maximum_name) {
        UChar32 codepoint;
        uint8_t encoded[U8_MAX_LENGTH];
        int32_t encoded_length = 0;
        U8_NEXT(chosen_bytes, cursor, (int32_t)chosen_length, codepoint);
        if (codepoint < 0) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid UTF-8 playout title");
            return false;
        }
        if (u_isUWhiteSpace(codepoint)) {
            if (has_content) pending_space = true;
            continue;
        }
        if (pending_space && written < maximum_name) {
            sanitized[written++] = ' ';
            pending_space = false;
        }
        if (u_iscntrl(codepoint) || codepoint == '/' || codepoint == '\\' ||
            codepoint == ':' || codepoint == '*' || codepoint == '?' ||
            codepoint == '"' || codepoint == '<' || codepoint == '>' || codepoint == '|') {
            encoded[0] = '_';
            encoded_length = 1;
        } else {
            int32_t position = 0;
            U8_APPEND_UNSAFE(encoded, position, (uint32_t)codepoint);
            encoded_length = position;
        }
        if (written + (size_t)encoded_length > maximum_name) break;
        memcpy(sanitized + written, encoded, (size_t)encoded_length);
        written += (size_t)encoded_length;
        has_content = true;
    }
    while (written > 0U && (sanitized[written - 1U] == ' ' ||
                            sanitized[written - 1U] == '.')) --written;
    index = 0U;
    while (index < written && (sanitized[index] == ' ' || sanitized[index] == '.')) ++index;
    if (index > 0U) {
        memmove(sanitized, sanitized + index, written - index);
        written -= index;
    }
    size_t device_end = 0U;
    while (device_end < written && sanitized[device_end] != '.') ++device_end;
    char device_name[8] = {0};
    if (device_end < sizeof(device_name)) {
        for (index = 0U; index < device_end; ++index) {
            unsigned char current = (unsigned char)sanitized[index];
            if (current >= 'a' && current <= 'z')
                current = (unsigned char)(current - ('a' - 'A'));
            device_name[index] = (char)current;
        }
    }
    const bool reserved = strcmp(device_name, "CON") == 0 ||
                          strcmp(device_name, "PRN") == 0 ||
                          strcmp(device_name, "AUX") == 0 ||
                          strcmp(device_name, "NUL") == 0 ||
                          (device_end == 4U &&
                           (strncmp(device_name, "COM", 3U) == 0 ||
                            strncmp(device_name, "LPT", 3U) == 0) &&
                           device_name[3] >= '1' && device_name[3] <= '9');
    if (reserved) written = 0U;
    if (written == 0U) {
        char simple[9];
        size_t digit = 0U;
        for (index = 0U; asset_id[index] != '\0' && digit < sizeof(simple) - 1U; ++index)
            if (asset_id[index] != '-') simple[digit++] = asset_id[index];
        simple[digit] = '\0';
        if (digit != 8U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid asset UUID");
            return false;
        }
        (void)snprintf(fallback, sizeof(fallback), "%s%s", fallback_prefix, simple);
        written = strlen(fallback);
        memcpy(sanitized, fallback, written);
    }
    (void)snprintf(output, VR_PLAYOUT_FILENAME_LIMIT + 1U, "%.*s.%s",
                   (int)written, sanitized, extension);
    return true;
}

static size_t trim_filename_prefix(const char *text, size_t length, size_t maximum,
                                   char *output, size_t capacity) {
    size_t copied = length < maximum ? length : maximum;
    if (copied >= capacity) copied = capacity - 1U;
    while (copied > 0U && ((text[copied] & 0xC0) == 0x80)) --copied;
    memcpy(output, text, copied);
    while (copied > 0U && (output[copied - 1U] == ' ' || output[copied - 1U] == '.'))
        --copied;
    output[copied] = '\0';
    return copied;
}

static bool collision_name(const char *filename, const char *asset_id,
                           unsigned int variant, char output[VR_PLAYOUT_FILENAME_LIMIT + 1U],
                           vr_error *error) {
    const char *dot = strrchr(filename, '.');
    const char *extension = dot == NULL ? "mp4" : dot + 1;
    size_t stem_length = dot == NULL ? strlen(filename) : (size_t)(dot - filename);
    char simple[9];
    size_t output_length = 0U;
    size_t simple_index = 0U;
    size_t cursor;
    if (variant == 0U) {
        (void)snprintf(output, VR_PLAYOUT_FILENAME_LIMIT + 1U, "%s", filename);
        return true;
    }
    if (variant == 2U) {
        (void)snprintf(output, VR_PLAYOUT_FILENAME_LIMIT + 1U, "%s.%s", asset_id, extension);
        return true;
    }
    for (cursor = 0U; asset_id[cursor] != '\0' && simple_index < 8U; ++cursor)
        if (asset_id[cursor] != '-') simple[simple_index++] = asset_id[cursor];
    simple[simple_index] = '\0';
    if (simple_index != 8U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid asset UUID");
        return false;
    }
    char stem[VR_PLAYOUT_FILENAME_LIMIT + 1U];
    const size_t maximum_stem = VR_PLAYOUT_FILENAME_LIMIT - 1U - strlen(extension) - 9U;
    const size_t trimmed_length = trim_filename_prefix(filename, stem_length,
        maximum_stem, stem, sizeof(stem));
    memcpy(output + output_length, stem, trimmed_length);
    output_length += trimmed_length;
    output[output_length++] = '-';
    memcpy(output + output_length, simple, sizeof(simple) - 1U);
    output_length += sizeof(simple) - 1U;
    output[output_length++] = '.';
    const size_t extension_length = strlen(extension);
    memcpy(output + output_length, extension, extension_length);
    output_length += extension_length;
    output[output_length] = '\0';
    return true;
}

static bool read_title(vr_db_pool *database, const char *task_id,
                       char **title, size_t *title_length, vr_error *error) {
    static const char sql[] =
        "SELECT COALESCE((SELECT COALESCE(NULLIF(trim(value_json->>'translated_title'),''),"
        " NULLIF(trim(value_json->>'source_title'),''),'') FROM app_settings WHERE key=$1),'')";
    char key[64];
    vr_db_result *result = NULL;
    const char *value;
    if (snprintf(key, sizeof(key), "task.title.%s", task_id) >= (int)sizeof(key)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task UUID");
        return false;
    }
    if (!vr_db_query_params(database, sql, 1, (const char *const[]){key},
                            &result, error)) return false;
    value = vr_db_result_value(result, 0U, 0U, title_length);
    if (vr_db_result_rows(result) != 1U || value == NULL ||
        (*title = result_copy(result, 0U, 0U, error)) == NULL) {
        vr_db_result_free(result);
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "task title is unavailable");
        return false;
    }
    *title_length = strlen(*title);
    vr_db_result_free(result);
    return true;
}

static bool copy_file_exclusive(int source, playout_destination *destination,
                                uint64_t size, playout_transfer *transfer,
                                vr_error *error) {
    unsigned char buffer[VR_PLAYOUT_TRANSFER_BUFFER];
    char temporary[NAME_MAX + 1U];
    int output = -1;
    bool temporary_created = false;
    bool okay = false;
    unsigned int attempt;
    for (attempt = 0U; attempt < 32U; ++attempt) {
        const uint64_t sequence = atomic_fetch_add_explicit(&playout_temp_sequence, 1U,
                                                             memory_order_relaxed);
        const int length = snprintf(temporary, sizeof(temporary),
                                    ".%s.incomplete-%ld-%" PRIu64,
                                    destination->basename, (long)getpid(), sequence);
        if (length < 0 || (size_t)length >= sizeof(temporary)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "playout temporary filename is too long");
            goto done;
        }
        output = openat(destination->directory, temporary,
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        S_IRUSR | S_IWUSR);
        if (output >= 0) {
            temporary_created = true;
            break;
        }
        if (errno != EEXIST) {
            vr_error_set(error, VR_ERROR_INTERNAL, "playout temporary file is unavailable");
            goto done;
        }
    }
    if (output < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout temporary filename collision");
        goto done;
    }
    uint64_t offset = 0U;
    while (offset < size) {
        const size_t requested = size - offset > sizeof(buffer)
            ? sizeof(buffer) : (size_t)(size - offset);
        ssize_t amount = pread(source, buffer, requested, (off_t)offset);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) {
            vr_error_set(error, VR_ERROR_INTERNAL, "source video changed during playout copy");
            goto done;
        }
        size_t written = 0U;
        while (written < (size_t)amount) {
            ssize_t count = write(output, buffer + written, (size_t)amount - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                vr_error_set(error, VR_ERROR_INTERNAL, "playout video copy failed");
                goto done;
            }
            written += (size_t)count;
        }
        offset += (uint64_t)amount;
    }
    if (fsync(output) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout video copy sync failed");
        goto done;
    }
    if (close(output) != 0) {
        output = -1;
        vr_error_set(error, VR_ERROR_INTERNAL, "playout video copy close failed");
        goto done;
    }
    output = -1;
    if (linkat(destination->directory, temporary, destination->directory,
               destination->basename, 0) == 0) {
        *transfer = PLAYOUT_TRANSFER_COPY;
    } else if (errno == EEXIST) {
        *transfer = PLAYOUT_TRANSFER_EXISTING;
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout destination install failed");
        goto done;
    }
    okay = true;
done:
    if (output >= 0) (void)close(output);
    if (temporary_created) (void)unlinkat(destination->directory, temporary, 0);
    return okay;
}

static bool secure_transfer(const char *storage_root, const char *storage_key,
                            int source, uint64_t size,
                            playout_destination *destination,
                            playout_transfer *transfer, vr_error *error) {
    struct stat status;
    int linked;
    if (fstat(source, &status) != 0 || !S_ISREG(status.st_mode) || size == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "source video missing or empty");
        return false;
    }
    if (fstatat(destination->directory, destination->basename, &status,
                AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(status.st_mode) || !S_ISREG(status.st_mode)) {
            vr_error_set(error, VR_ERROR_CONFLICT, "existing playout destination is unsafe");
            return false;
        }
        *transfer = PLAYOUT_TRANSFER_EXISTING;
        return true;
    }
    if (errno != ENOENT) {
        vr_error_set(error, VR_ERROR_INTERNAL, "playout destination is unavailable");
        return false;
    }
    linked = vr_storage_link_file(storage_root, storage_key,
                                  destination->directory, destination->basename, error);
    if (linked == 0) {
        *transfer = PLAYOUT_TRANSFER_HARDLINK;
        return true;
    }
    if (linked == 1) {
        *transfer = PLAYOUT_TRANSFER_EXISTING;
        vr_error_clear(error);
        return true;
    }
    vr_error_clear(error);
    return copy_file_exclusive(source, destination, size, transfer, error);
}

static bool verify_destination(playout_destination *destination, char digest[65],
                               struct stat *file_status, vr_error *error) {
    uint64_t size;
    int descriptor = openat(destination->directory, destination->basename,
                            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        vr_error_set(error, errno == ELOOP ? VR_ERROR_CONFLICT : VR_ERROR_INTERNAL,
                     errno == ELOOP ? "existing playout destination is unsafe" :
                                      "playout destination is unavailable");
        return false;
    }
    if (fstat(descriptor, file_status) != 0 || !S_ISREG(file_status->st_mode) ||
        !vr_storage_fd_sha256(descriptor, digest, &size, error)) {
        (void)close(descriptor);
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsafe playout path component");
        return false;
    }
    (void)close(descriptor);
    return true;
}

static const char *transfer_text(playout_transfer transfer) {
    return transfer == PLAYOUT_TRANSFER_HARDLINK ? "hardlink" : "copy";
}

static bool register_playout_reference(vr_db_pool *database, const char *key,
                                       const char *digest, uint64_t size,
                                       const char *link_id, vr_error *error) {
    static const char object_sql[] =
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
        "VALUES($1,$2,$3::bigint,'live',now()+interval '365 days') "
        "ON CONFLICT(storage_key) DO UPDATE SET checksum_sha256=$2,size_bytes=$3::bigint,"
        "state='live',retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until),"
        "updated_at=now() WHERE storage_objects.state<>'deleting' RETURNING storage_key";
    static const char ref_sql[] =
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) "
        "VALUES($1,'playout',$2::uuid,'source_video') ON CONFLICT DO NOTHING";
    char size_text[32];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    bool okay = false;
    (void)snprintf(size_text, sizeof(size_text), "%" PRIu64, size);
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, object_sql, 3,
            (const char *const[]){key, digest, size_text}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "garbage collector has fenced this object; retry with a new key");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!query_command(transaction, ref_sql, 2,
                       (const char *const[]){key, link_id}, error)) goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    return okay;
}

int vr_task_asset_add_playout(vr_db_pool *database, const char *storage_root,
                              const char *playout_root, const char *task_id,
                              const char *asset_id, char **response,
                              vr_error *error) {
    static const char task_sql[] =
        "SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND "
        " (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)))";
    static const char asset_sql[] =
        "SELECT id::text,kind::text,storage_key FROM assets WHERE id=$1::uuid AND task_id=$2::uuid";
    static const char historical_sql[] =
        "SELECT id::text,task_id::text,source_checksum,status,relative_media_path,transfer_mode "
        "FROM playout_asset_links WHERE asset_id=$1::uuid AND ffplayout_channel_id=1 "
        "AND runtime_engine='python'";
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('videoroll:playout:filename',0))";
    static const char previous_sql[] =
        "SELECT relative_media_path,source_checksum,runtime_engine FROM playout_asset_links "
        "WHERE asset_id=$1::uuid AND ffplayout_channel_id=1";
    static const char occupied_sql[] =
        "SELECT EXISTS(SELECT 1 FROM playout_asset_links WHERE relative_media_path=$1)";
    static const char insert_sql[] =
        "INSERT INTO playout_asset_links(id,task_id,asset_id,source_asset_id,"
        "ffplayout_channel_id,relative_media_path,playout_path,source_checksum,runtime_engine,status) "
        "VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$2::uuid,1,$3,$4,$5,'rust-v2','staging') "
        "ON CONFLICT(asset_id,ffplayout_channel_id) DO UPDATE SET "
        "asset_id=excluded.asset_id,status='staging',updated_at=now() "
        "WHERE playout_asset_links.runtime_engine='rust-v2' "
        "RETURNING id::text,source_checksum,playout_path";
    static const char ready_sql[] =
        "UPDATE playout_asset_links SET status='ready',transfer_mode=$1,updated_at=now() "
        "WHERE id=$2::uuid";
    vr_db_result *result = NULL;
    vr_db_transaction *transaction = NULL;
    char *key = NULL;
    char canonical_task_id[37];
    char *canonical_asset_id = NULL;
    char *title = NULL;
    char *source_link_id = NULL;
    char *relative = NULL;
    char *link_id = NULL;
    char *stored_checksum = NULL;
    char *stored_path = NULL;
    char *response_body = NULL;
    const char *task_param[] = {canonical_task_id};
    const char *asset_params[] = {asset_id, canonical_task_id};
    size_t title_length = 0U;
    uint64_t source_size = 0U;
    uint64_t hashed_size = 0U;
    uint64_t registered_size = 0U;
    char source_digest[65];
    char destination_digest[65];
    char registered_digest[65];
    char extension[5];
    char safe_name[VR_PLAYOUT_FILENAME_LIMIT + 1U];
    char candidate[VR_PLAYOUT_FILENAME_LIMIT + 1U];
    char canonical_root[PATH_MAX];
    char absolute_path[PATH_MAX + VR_PLAYOUT_RELATIVE_LIMIT + 2U];
    struct stat source_status;
    struct stat destination_status;
    playout_destination destination = {-1, {0}};
    int source_fd = -1;
    int root_fd = -1;
    bool task_exists = false;
    bool another_path_exists = false;
    bool historical = false;
    bool okay = false;
    int status = 500;

    if (response != NULL) *response = NULL;
    vr_error_clear(error);
    if (database == NULL || response == NULL || !uuid_text(task_id) || !uuid_text(asset_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "task and asset must be UUIDs");
        return 400;
    }
    memcpy(canonical_task_id, task_id, sizeof(canonical_task_id));
    for (size_t uuid_index = 0U; uuid_index < 36U; ++uuid_index) {
        if (canonical_task_id[uuid_index] >= 'A' && canonical_task_id[uuid_index] <= 'F')
            canonical_task_id[uuid_index] = (char)(canonical_task_id[uuid_index] + ('a' - 'A'));
    }
    if (!query_exists(database, NULL, task_sql, 1, task_param, &task_exists, error)) goto done;
    if (!task_exists) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        status = 404;
        goto done;
    }
    if (!vr_db_query_params(database, asset_sql, 2, asset_params, &result, error)) goto done;
    const char *asset_kind = vr_db_result_rows(result) == 1U
        ? vr_db_result_value(result, 0U, 1U, NULL) : NULL;
    if (asset_kind == NULL || strcmp(asset_kind, "video_final") != 0) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "final task video not found");
        status = 404;
        goto done;
    }
    canonical_asset_id = result_copy(result, 0U, 0U, error);
    key = result_copy(result, 0U, 2U, error);
    vr_db_result_free(result);
    result = NULL;
    if (canonical_asset_id == NULL || key == NULL) goto done;
    if (!vr_storage_key_valid(key, strlen(key))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        status = 400;
        goto done;
    }
    source_fd = vr_storage_open_file(storage_root, key, &source_size, error);
    if (source_fd < 0) {
        if (error->code == VR_ERROR_NOT_FOUND)
            vr_error_set(error, VR_ERROR_INTERNAL, "source video is unavailable");
        goto done;
    }
    if (!vr_storage_fd_sha256(source_fd, source_digest, &hashed_size, error)) goto done;
    source_size = hashed_size;
    if (source_size == 0U || source_size > VR_PLAYOUT_VIDEO_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "ffplayout source video size invalid");
        status = 400;
        goto done;
    }
    if (!vr_db_query_params(database, historical_sql, 1,
                            (const char *const[]){canonical_asset_id}, &result, error)) goto done;
    historical = vr_db_result_rows(result) == 1U;
    if (historical) {
        char *historical_task = result_copy(result, 0U, 1U, error);
        char *historical_checksum = result_copy(result, 0U, 2U, error);
        char *historical_status = result_copy(result, 0U, 3U, error);
        relative = result_copy(result, 0U, 4U, error);
        char *historical_transfer = result_copy(result, 0U, 5U, error);
        source_link_id = result_copy(result, 0U, 0U, error);
        if (historical_task == NULL || historical_checksum == NULL ||
            historical_status == NULL || relative == NULL || source_link_id == NULL) {
            free(historical_task); free(historical_checksum); free(historical_status);
            free(historical_transfer);
            goto done;
        }
        if (strcmp(historical_task, canonical_task_id) != 0 ||
            strcmp(historical_checksum, source_digest) != 0 ||
            strcmp(historical_status, "ready") != 0) {
            free(historical_task); free(historical_checksum); free(historical_status);
            free(historical_transfer);
            vr_error_set(error, VR_ERROR_CONFLICT, "historical playout identity changed");
            status = 409;
            goto done;
        }
        const bool transfer_missing = historical_transfer == NULL;
        const bool transfer_known = !transfer_missing &&
            (strcmp(historical_transfer, "copy") == 0 ||
             strcmp(historical_transfer, "hardlink") == 0);
        if (!transfer_known) {
            free(historical_task); free(historical_checksum); free(historical_status);
            free(historical_transfer);
            vr_error_set(error, VR_ERROR_UNAVAILABLE,
                         transfer_missing ? "playout transfer mode missing" :
                                            "unrecognized playout transfer mode");
            goto done;
        }
        free(historical_task); free(historical_checksum); free(historical_status);
        free(historical_transfer);
        vr_db_result_free(result);
        result = NULL;
        root_fd = open_playout_root(playout_root, canonical_root, error);
        if (root_fd < 0) goto done;
        bool exists = false;
        if (!open_playout_destination(root_fd, relative, true, &destination,
                                      &exists, error)) goto done;
        playout_transfer transfer;
        if (!secure_transfer(storage_root, key, source_fd, source_size,
                             &destination, &transfer, error) ||
            !verify_destination(&destination, destination_digest,
                                &destination_status, error)) goto done;
        if (strcmp(destination_digest, source_digest) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "historical playout media checksum mismatch");
            status = 409;
            goto done;
        }
        if (!query_response(database, source_link_id, &response_body, error)) goto done;
        *response = response_body;
        response_body = NULL;
        okay = true;
        status = 200;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;

        if (!read_title(database, canonical_task_id, &title, &title_length, error) ||
        !safe_filename(title, title_length, key, canonical_asset_id,
                       safe_name, extension, error)) goto done;
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, advisory_sql, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, previous_sql, 1,
            (const char *const[]){canonical_asset_id}, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        char *engine = result_copy(result, 0U, 2U, error);
        stored_checksum = result_copy(result, 0U, 1U, error);
        relative = result_copy(result, 0U, 0U, error);
        if (engine == NULL || stored_checksum == NULL || relative == NULL) {
            free(engine);
            goto done;
        }
        if (strcmp(engine, "rust-v2") != 0 || strcmp(stored_checksum, source_digest) != 0) {
            free(engine);
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "historical or changed playout link requires reconciliation");
            status = 409;
            goto done;
        }
        free(engine);
        root_fd = open_playout_root(playout_root, canonical_root, error);
        if (root_fd < 0) goto done;
        bool exists = false;
        if (!open_playout_destination(root_fd, relative, true, &destination,
                                      &exists, error)) goto done;
    } else {
        bool chosen = false;
        root_fd = open_playout_root(playout_root, canonical_root, error);
        if (root_fd < 0) goto done;
        for (unsigned int variant = 0U; variant < 3U; ++variant) {
            if (!collision_name(safe_name, canonical_asset_id, variant,
                                candidate, error)) goto done;
            int relative_length = snprintf(absolute_path, sizeof(absolute_path),
                                           "VideoRoll/%s", candidate);
            if (relative_length < 0 || (size_t)relative_length > VR_PLAYOUT_RELATIVE_LIMIT) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid playout basename");
                status = 400;
                goto done;
            }
            if (!query_exists(database, transaction, occupied_sql, 1,
                              (const char *const[]){absolute_path},
                              &another_path_exists, error)) goto done;
            if (another_path_exists) continue;
            bool exists = false;
            if (!open_playout_destination(root_fd, absolute_path, true,
                                          &destination, &exists, error)) goto done;
            if (exists) {
                (void)close(destination.directory);
                destination.directory = -1;
                continue;
            }
            relative = malloc(strlen(absolute_path) + 1U);
            if (relative == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to allocate playout media path");
                goto done;
            }
            memcpy(relative, absolute_path, strlen(absolute_path) + 1U);
            chosen = true;
            break;
        }
        if (!chosen) {
            vr_error_set(error, VR_ERROR_CONFLICT, "cannot allocate unique playout filename");
            status = 409;
            goto done;
        }
    }
    if (snprintf(absolute_path, sizeof(absolute_path), "%s/%s",
                 canonical_root, relative) < 0 ||
        strlen(canonical_root) + 1U + strlen(relative) >= sizeof(absolute_path)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "playout path is too long");
        status = 400;
        goto done;
    }
    if (!vr_db_transaction_query(transaction, insert_sql, 5,
            (const char *const[]){canonical_task_id, canonical_asset_id, relative,
                                  absolute_path, source_digest}, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "asset already linked by an original VideoRoll channel");
        status = 409;
        goto done;
    }
    link_id = result_copy(result, 0U, 0U, error);
    free(stored_checksum);
    stored_checksum = result_copy(result, 0U, 1U, error);
    free(stored_path);
    stored_path = result_copy(result, 0U, 2U, error);
    vr_db_result_free(result);
    result = NULL;
    if (link_id == NULL || stored_checksum == NULL || stored_path == NULL) goto done;
    if (strcmp(stored_checksum, source_digest) != 0 || strcmp(stored_path, absolute_path) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "ffplayout file already registered with different identity");
        status = 409;
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;

    playout_transfer transfer;
    if (!secure_transfer(storage_root, key, source_fd, source_size,
                         &destination, &transfer, error) ||
        !verify_destination(&destination, destination_digest,
                            &destination_status, error)) goto done;
    if (strcmp(destination_digest, source_digest) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "ffplayout media checksum mismatch");
        status = 409;
        goto done;
    }
    if (transfer == PLAYOUT_TRANSFER_EXISTING) {
        if (fstat(source_fd, &source_status) != 0) {
            vr_error_set(error, VR_ERROR_INTERNAL, "source video is unavailable");
            goto done;
        }
        transfer = source_status.st_dev == destination_status.st_dev &&
                   source_status.st_ino == destination_status.st_ino
            ? PLAYOUT_TRANSFER_HARDLINK : PLAYOUT_TRANSFER_COPY;
    }
    if (!vr_storage_file_sha256(storage_root, key, registered_digest,
                                &registered_size, error)) goto done;
    if (!register_playout_reference(database, key, registered_digest, registered_size,
                                    link_id, error)) goto done;
    if (!pool_command(database, ready_sql, 2,
                      (const char *const[]){transfer_text(transfer), link_id}, error)) goto done;
    if (!query_response(database, link_id, &response_body, error)) goto done;
    *response = response_body;
    response_body = NULL;
    okay = true;
    status = 200;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    if (destination.directory >= 0) (void)close(destination.directory);
    if (root_fd >= 0) (void)close(root_fd);
    if (source_fd >= 0) (void)close(source_fd);
    free(key);
    free(canonical_asset_id);
    free(title);
    free(source_link_id);
    free(relative);
    free(link_id);
    free(stored_checksum);
    free(stored_path);
    free(response_body);
    if (!okay && status == 500 && error != NULL && error->code != VR_ERROR_NONE)
        status = error_status(error);
    return status;
}

#if defined(VR_WITH_V2_PLAYOUT_IMPORT_SOURCE) && VR_WITH_V2_PLAYOUT_IMPORT_SOURCE == 1
#include "playout_v2_import_draft.inc"
#endif
