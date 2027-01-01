#define _GNU_SOURCE
#include "videoroll/local_embedding_execution.h"
#include "videoroll/config.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "local_inference_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define MODEL_PATH_MAX 4096U
#define MODEL_NAME_MAX (96U * 4U)

static vr_embed_exec_outcome fail(vr_error *e, vr_error_code code, const char *message,
    vr_embed_exec_outcome outcome) {
    vr_error_set(e, code, "%s", message);
    return outcome;
}
static int64_t now_ms(void) {
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) ? -1 :
        (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static bool active(int64_t deadline, const atomic_bool *cancel) {
    int64_t n = now_ms();
    return n >= 0 && n < deadline && (!cancel || !atomic_load(cancel));
}
static bool openvino_device(const char *s) {
    return s && (!strcasecmp(s, "openvino") || !strcasecmp(s, "openvino:CPU") ||
        !strcasecmp(s, "openvino:GPU") || !strcasecmp(s, "openvino:GPU.0") ||
        !strcasecmp(s, "openvino:GPU.1"));
}
/* Rust takes 96 Unicode scalars after substituting path separators. */
static bool model_name(const char *model, char output[MODEL_NAME_MAX + 1U]) {
    if (!model) return false;
    size_t length = strnlen(model, MODEL_PATH_MAX + 1U), used = 0;
    if (!length || length > MODEL_PATH_MAX) return false;
    unsigned scalars = 0;
    for (int32_t at = 0; at < (int32_t)length && scalars < 96U;) {
        int32_t start = at;
        UChar32 cp;
        U8_NEXT((const uint8_t *)model, at, (int32_t)length, cp);
        if (cp < 0) return false;
        int8_t category = u_charType(cp);
        if (cp == '/' || cp == '\\') {
            output[used++] = '-';
            if (++scalars < 96U) { output[used++] = '-'; ++scalars; }
            continue;
        }
        if (u_isUAlphabetic(cp) || category == U_DECIMAL_DIGIT_NUMBER ||
            category == U_LETTER_NUMBER || category == U_OTHER_NUMBER ||
            cp == '.' || cp == '_' || cp == '-') {
            size_t bytes = (size_t)(at - start);
            memcpy(output + used, model + start, bytes);
            used += bytes;
        } else output[used++] = '-';
        ++scalars;
    }
    output[used] = '\0';
    return used && strcmp(output, ".") && strcmp(output, "..");
}
static int open_path(int parent, const char *path, int flags, uint64_t resolve) {
    const struct open_how how = {
        .flags = (uint64_t)(unsigned)(flags | O_CLOEXEC | O_NOFOLLOW),
        .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | resolve,
    };
    return (int)syscall(SYS_openat2, parent, path, &how, sizeof(how));
}
static int open_inside(int parent, const char *path, int flags) {
    return open_path(parent, path, flags, RESOLVE_BENEATH | RESOLVE_NO_XDEV);
}
static bool same_dir(const char *path, int fd) {
    struct stat a, b;
    return !fstat(fd, &a) && !lstat(path, &b) && S_ISDIR(b.st_mode) &&
        a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
static char *canonical_directory(const char *path) {
    if (!path || path[0] != '/' || strnlen(path, MODEL_PATH_MAX + 1U) > MODEL_PATH_MAX) return NULL;
    char *dir = realpath(path, NULL);
    if (dir && strlen(dir) <= MODEL_PATH_MAX) return dir;
    free(dir);
    return NULL;
}
static bool model_lock(int fd, int64_t deadline, const atomic_bool *cancel) {
    while (active(deadline, cancel)) {
        if (!flock(fd, LOCK_SH | LOCK_NB)) return true;
        if (errno != EWOULDBLOCK && errno != EINTR) return false;
        const struct timespec pause = {.tv_nsec = 10000000L};
        (void)nanosleep(&pause, NULL);
    }
    return false;
}
static bool model_file(int dir, const char *path, bool optional) {
    int fd = open_inside(dir, path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return optional && errno == ENOENT;
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode);
    close(fd);
    return ok;
}
static bool model_files(int dir) {
    if (!model_file(dir, "tokenizer.json", false) ||
        !model_file(dir, "sentence_bert_config.json", true)) return false;
    struct stat st;
    if (!fstatat(dir, "openvino_model.xml", &st, AT_SYMLINK_NOFOLLOW)) {
        if (S_ISREG(st.st_mode)) return model_file(dir, "openvino_model.xml", false) &&
            model_file(dir, "openvino_model.bin", false);
        if (!S_ISDIR(st.st_mode)) return false;
    } else if (errno != ENOENT) return false;
    return model_file(dir, "openvino/openvino_model.xml", false) &&
        model_file(dir, "openvino/openvino_model.bin", false);
}
static char *request_json(const char *path, const char *device, const char *text,
    size_t length, size_t *request_len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj = doc ? yyjson_mut_obj(doc) : NULL;
    char *request = NULL;
    if (obj && yyjson_mut_obj_add_strcpy(doc, obj, "kind", "embedding") &&
        yyjson_mut_obj_add_strcpy(doc, obj, "model_path", path) &&
        yyjson_mut_obj_add_strcpy(doc, obj, "device", device) &&
        yyjson_mut_obj_add_val(doc, obj, "text", yyjson_mut_strncpy(doc, text, length))) {
        yyjson_mut_doc_set_root(doc, obj);
        request = yyjson_mut_write(doc, 0, request_len);
    }
    yyjson_mut_doc_free(doc);
    return request;
}
vr_embed_exec_outcome vr_local_embedding_execute(const char *model_dir, const char *model,
    const char *device, double timeout_seconds, size_t dimensions, const char *text, size_t length,
    int64_t caller_deadline, const atomic_bool *cancel, vr_embedding_vector *out, vr_error *e) {
    if (!out || !e) return VR_EMBED_EXEC_HELD;
    memset(out, 0, sizeof(*out));
    if (!openvino_device(device)) return fail(e, VR_ERROR_INVALID_ARGUMENT,
        "local embedding requires an OpenVINO device", VR_EMBED_EXEC_FAILED);
    size_t offset, trimmed;
    if (!text || length > 128U * 1024U ||
        !vr_management_trim_unicode_space(text, length, &offset, &trimmed) || !trimmed)
        return fail(e, VR_ERROR_INVALID_ARGUMENT, "local embedding text size invalid", VR_EMBED_EXEC_FAILED);
    if (!model_dir || !isfinite(timeout_seconds) || timeout_seconds < 1. || timeout_seconds > 600. ||
        !dimensions || dimensions > VR_EMBEDDING_VECTOR_MAX_DIMENSIONS)
        return fail(e, VR_ERROR_INVALID_ARGUMENT, "local embedding settings invalid", VR_EMBED_EXEC_FAILED);
    char name[MODEL_NAME_MAX + 1U];
    if (!model_name(model, name)) return fail(e, VR_ERROR_INVALID_ARGUMENT,
        "invalid embedding model name", VR_EMBED_EXEC_FAILED);
    int64_t now = now_ms();
    if (now < 0) return fail(e, VR_ERROR_UNAVAILABLE, "local embedding clock unavailable", VR_EMBED_EXEC_FAILED);
    int64_t deadline = now + (int64_t)ceil(timeout_seconds * 1000.);
    if (caller_deadline && caller_deadline < deadline) deadline = caller_deadline;
    if (!active(deadline, cancel)) return fail(e, VR_ERROR_UNAVAILABLE,
        "local embedding interrupted", VR_EMBED_EXEC_DEADLINE);

    int root_fd = -1, dir_fd = -1, model_fd = -1;
    char *root = NULL, *dir = NULL, *path = NULL, *request = NULL, *reply = NULL;
    size_t request_len = 0, reply_len = 0;
    vr_json_document *doc = NULL;
    vr_json_value value = NULL;
    vr_embed_exec_outcome outcome = VR_EMBED_EXEC_FAILED;
    vr_error_set(e, VR_ERROR_UNAVAILABLE, "local model not downloaded or unavailable");
    const char *model_root = vr_config_embedding_model_root();
    const char *trusted = getenv("SUBTITLE_RAG_EMBEDDING_MODEL_DIR");
    root = canonical_directory(trusted ? trusted : model_root);
    if (!root || !strcmp(root, "/")) goto done;
    dir = !strcmp(model_dir, model_root) ? strdup(root) : canonical_directory(model_dir);
    if (!dir) goto done;
    size_t root_len = strlen(root);
    if (strncmp(dir, root, root_len) || (dir[root_len] && dir[root_len] != '/')) {
        vr_error_set(e, VR_ERROR_INVALID_ARGUMENT, "embedding directory outside trusted root");
        goto done;
    }
    root_fd = open_path(AT_FDCWD, root, O_RDONLY | O_DIRECTORY, 0);
    if (root_fd < 0 || !model_lock(root_fd, deadline, cancel)) goto done;
    if (dir[root_len]) {
        dir_fd = open_inside(root_fd, dir + root_len + 1U, O_RDONLY | O_DIRECTORY);
        if (dir_fd < 0 || !model_lock(dir_fd, deadline, cancel)) goto done;
    }
    model_fd = open_inside(dir_fd < 0 ? root_fd : dir_fd, name, O_RDONLY | O_DIRECTORY);
    if (model_fd < 0 || !model_files(model_fd) ||
        asprintf(&path, "%s/%s", dir, name) < 0) goto done;
    if (strlen(path) > MODEL_PATH_MAX || !same_dir(root, root_fd) ||
        !same_dir(dir, dir_fd < 0 ? root_fd : dir_fd) || !same_dir(path, model_fd)) goto done;
    request = request_json(path, device, text, length, &request_len);
    if (!request) goto done;
    vr_native_reply status = vr_embedding_inference_request(request, request_len, deadline, cancel, &doc, &value, e);
    if (status == VR_NATIVE_REPLY_UNREAPED) {
        /* Preserve model locks for the process lifetime if the child could
         * still hold the model. The shared transport refuses further starts. */
        root_fd = dir_fd = -1;
        outcome = VR_EMBED_EXEC_HELD;
        vr_error_set(e, VR_ERROR_UNAVAILABLE, "local inference child could not be reaped");
        goto done;
    }
    if (status != VR_NATIVE_REPLY_OK || !same_dir(path, model_fd)) {
        vr_error_set(e, VR_ERROR_UNAVAILABLE, "local model inference failed (check runtime, model and device)");
        goto done;
    }
    if (vr_json_value_write(doc, value, VR_EMBEDDING_RESPONSE_MAX_BYTES, &reply, &reply_len, e) &&
        vr_subtitle_embedding_response(VR_EMBEDDING_LOCAL, dimensions, reply, reply_len, out, e))
        outcome = VR_EMBED_EXEC_OK;
done:
    if (request) { vr_crypto_clear(request, request_len); free(request); }
    if (reply) { vr_crypto_clear(reply, reply_len); free(reply); }
    vr_json_document_free(doc);
    free(path); free(dir); free(root);
    if (model_fd >= 0) close(model_fd);
    if (dir_fd >= 0) close(dir_fd);
    if (root_fd >= 0) close(root_fd);
    if (outcome != VR_EMBED_EXEC_HELD && !active(deadline, cancel))
        outcome = fail(e, VR_ERROR_UNAVAILABLE, "local embedding interrupted", VR_EMBED_EXEC_DEADLINE);
    if (outcome != VR_EMBED_EXEC_OK) memset(out, 0, sizeof(*out));
    return outcome;
}
