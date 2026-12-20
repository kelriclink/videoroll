#define _GNU_SOURCE

#include "videoroll/storage.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VR_STORAGE_KEY_LIMIT 1024U

static bool storage_component_is_symlink(int directory, const char *name) {
    struct stat status;
    return fstatat(directory, name, &status, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISLNK(status.st_mode);
}

static void set_storage_open_error(vr_error *error, int directory,
                                   const char *name, int cause,
                                   const char *unavailable_message) {
    if (cause == ENOENT) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "%s", unavailable_message);
    } else if ((cause == ELOOP || cause == ENOTDIR) &&
               storage_component_is_symlink(directory, name)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "symbolic link in storage path");
    } else {
        vr_error_set(error, VR_ERROR_INTERNAL, "%s", unavailable_message);
    }
}

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width, uint32_t *codepoint) {
    unsigned char first;
    size_t needed;
    uint32_t value;
    size_t index;
    if (remaining == 0U) return false;
    first = text[0];
    if (first < 0x80U) {
        *width = 1U;
        *codepoint = first;
        return true;
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        needed = 2U;
        value = (uint32_t)(first & 0x1FU);
    } else if (first >= 0xE0U && first <= 0xEFU) {
        needed = 3U;
        value = (uint32_t)(first & 0x0FU);
    } else if (first >= 0xF0U && first <= 0xF4U) {
        needed = 4U;
        value = (uint32_t)(first & 0x07U);
    } else {
        return false;
    }
    if (remaining < needed) return false;
    for (index = 1U; index < needed; ++index) {
        if ((text[index] & 0xC0U) != 0x80U) return false;
        value = (value << 6U) | (uint32_t)(text[index] & 0x3FU);
    }
    if ((needed == 3U && value < 0x800U) ||
        (needed == 4U && value < 0x10000U) ||
        (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
        return false;
    }
    *width = needed;
    *codepoint = value;
    return true;
}

static int open_storage_key(const char *storage_root, const char *key,
                            size_t key_length, vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    size_t cursor = 0U;
    int directory;

    if (storage_root == NULL || storage_root[0] == '\0' || key == NULL ||
        key_length == 0U || key_length > VR_STORAGE_KEY_LIMIT || strlen(key) != key_length ||
        key[0] == '/' || memchr(key, '\\', key_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return -1;
    }
    for (cursor = 0U; cursor < key_length;) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)key + cursor, key_length - cursor,
                         &width, &codepoint) || codepoint < 0x20U ||
            (codepoint >= 0x7FU && codepoint <= 0x9FU)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
            return -1;
        }
        cursor += width;
    }
    memcpy(path, key, key_length);
    path[key_length] = '\0';
    directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "storage root is unavailable");
        return -1;
    }
    cursor = 0U;
    while (cursor < key_length) {
        size_t end = cursor;
        int next;
        while (end < key_length && path[end] != '/') ++end;
        if (end == cursor || (end - cursor == 1U && path[cursor] == '.') ||
            (end - cursor == 2U && path[cursor] == '.' && path[cursor + 1U] == '.')) {
            (void)close(directory);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
            return -1;
        }
        if (end == key_length) {
            next = openat(directory, path + cursor,
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (next < 0) {
                const int cause = errno;
                set_storage_open_error(error, directory, path + cursor, cause,
                                       "storage file is unavailable");
            }
            (void)close(directory);
            return next;
        }
        path[end] = '\0';
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            const int cause = errno;
            set_storage_open_error(error, directory, path + cursor, cause,
                                   "storage path is unavailable");
            (void)close(directory);
            return -1;
        }
        (void)close(directory);
        directory = next;
        cursor = end + 1U;
    }
    (void)close(directory);
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
    return -1;
}

bool vr_storage_read_file(const char *storage_root, const char *storage_key,
                          size_t max_bytes, char **contents,
                          size_t *contents_length, vr_error *error) {
    struct stat status;
    unsigned char extra;
    char *buffer;
    size_t offset = 0U;
    int descriptor;

    if (contents == NULL || contents_length == NULL || max_bytes == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage read arguments");
        return false;
    }
    *contents = NULL;
    *contents_length = 0U;
    vr_error_clear(error);
    if (storage_key == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return false;
    }
    descriptor = open_storage_key(storage_root, storage_key, strlen(storage_key), error);
    if (descriptor < 0) return false;
    if (fstat(descriptor, &status) != 0) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to inspect storage file");
        return false;
    }
    if (!S_ISREG(status.st_mode)) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INTERNAL, "storage file is not regular");
        return false;
    }
    if (status.st_size < 0 || (uintmax_t)status.st_size > (uintmax_t)max_bytes) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "storage file exceeds the read budget");
        return false;
    }
    buffer = malloc((size_t)status.st_size + 1U);
    if (buffer == NULL) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate storage read buffer");
        return false;
    }
    while (offset < (size_t)status.st_size) {
        const ssize_t count = read(descriptor, buffer + offset, (size_t)status.st_size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        offset += (size_t)count;
    }
    if (offset == (size_t)status.st_size) {
        ssize_t count;
        do {
            count = read(descriptor, &extra, 1U);
        } while (count < 0 && errno == EINTR);
        if (count != 0) offset = 0U;
    }
    (void)close(descriptor);
    if (offset != (size_t)status.st_size || offset > max_bytes) {
        free(buffer);
        vr_error_set(error, VR_ERROR_INTERNAL, "storage file changed during read");
        return false;
    }
    buffer[offset] = '\0';
    *contents = buffer;
    *contents_length = offset;
    return true;
}
