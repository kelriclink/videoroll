#define _GNU_SOURCE
#include "videoroll/subtitle_model_store.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/json.h"
#include "videoroll/catalog_dns.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/snapshot_request_tuple.h"
#include "subtitle_model_proxy_private.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <netinet/in.h>
#include <time.h>
#include <unicode/utf8.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zip.h>
#include "vr_model_registry.h"
#include <openssl/evp.h>
#include <sys/xattr.h>

/* C model writers agree on a lock on the open root directory, allowing
 * model readers to continue while replacement content is staged. */
static bool model_writes_enabled(void) {
    const char *x = getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return x && (!strcmp(x, "1") || !strcmp(x, "true"));
}
static bool request_cancelled(const atomic_bool *cancel) {
    return cancel && atomic_load(cancel);
}
/* Installed trees carry an optional content digest in an xattr, not in an
 * archive-controlled file. Check every member's metadata before using it.
 * Legacy imports and filesystems without user xattrs hash once per ASR job. */
#define REVISION_ATTR "user.videoroll.whisper.v1"
typedef struct { unsigned char metadata[32], content[32]; } model_digest;
typedef struct {
    EVP_MD_CTX *metadata, *content;
    vr_storage_digest_guard guard;
    void *ctx;
    vr_error *error;
    size_t entries;
} model_walk;

static int byte_order(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}
static bool digest_tree(model_walk *walk, int dir, unsigned depth) {
    if (depth > 128U) return false;
    struct dirent **list = NULL;
    int n = scandirat(dir, ".", &list, NULL, byte_order);
    if (n < 0) return false;
    bool ok = true;
    for (int i = 0; ok && i < n; ++i) {
        const char *name = list[i]->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (++walk->entries > 1000000U || (walk->guard && !walk->guard(walk->ctx, walk->error))) {
            ok = false; break;
        }
        struct stat st;
        int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) { ok = false; break; }
        if (fstat(fd, &st) || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) {
            close(fd); ok = false; break;
        }
        bool child = S_ISDIR(st.st_mode);
        uint64_t meta[] = {st.st_dev, st.st_ino, (uint64_t)st.st_size, (uint64_t)st.st_mtim.tv_sec,
            (uint64_t)st.st_mtim.tv_nsec, (uint64_t)st.st_ctim.tv_sec, (uint64_t)st.st_ctim.tv_nsec};
        /* NUL-delimited names and explicit directory end markers. */
        const char type = child ? 'D' : 'F';
        ok = EVP_DigestUpdate(walk->metadata, &type, 1) && EVP_DigestUpdate(walk->metadata, name, strlen(name)+1) &&
            EVP_DigestUpdate(walk->metadata, meta, sizeof(meta));
        if (ok && walk->content) {
            ok = EVP_DigestUpdate(walk->content, &type, 1) && EVP_DigestUpdate(walk->content, name, strlen(name)+1);
            if (ok && !child) {
                char hex[65]; uint64_t size;
                ok = vr_storage_fd_sha256_controlled(fd, hex, &size, walk->guard, walk->ctx, walk->error) &&
                    EVP_DigestUpdate(walk->content, hex, 64);
            }
        }
        if (ok && child) ok = digest_tree(walk, fd, depth+1);
        close(fd);
    }
    for (int i = 0; i < n; ++i) free(list[i]);
    free(list);
    return ok && EVP_DigestUpdate(walk->metadata, "E", 1) &&
        (!walk->content || EVP_DigestUpdate(walk->content, "E", 1));
}

bool vr_model_revision(int dir, bool installing, vr_storage_digest_guard guard,
                       void *ctx, char hex[65], vr_error *error) {
    model_digest cached, actual;
    bool hit = !installing && fgetxattr(dir, REVISION_ATTR, &cached, sizeof(cached)) == sizeof(cached);
    for (;;) {
        model_walk walk = {.metadata=EVP_MD_CTX_new(), .content=hit?NULL:EVP_MD_CTX_new(),
                           .guard=guard, .ctx=ctx, .error=error};
        bool ok = walk.metadata && EVP_DigestInit_ex(walk.metadata, EVP_sha256(), NULL) &&
            (hit || (walk.content && EVP_DigestInit_ex(walk.content, EVP_sha256(), NULL))) &&
            digest_tree(&walk, dir, 0) && EVP_DigestFinal_ex(walk.metadata, actual.metadata, NULL) &&
            (hit || EVP_DigestFinal_ex(walk.content, actual.content, NULL));
        EVP_MD_CTX_free(walk.metadata); EVP_MD_CTX_free(walk.content);
        if (!ok) return false;
        if (!hit) break;
        if (!memcmp(actual.metadata, cached.metadata, sizeof(actual.metadata))) { actual=cached; break; }
        hit=false;
    }
    if (installing) (void)fsetxattr(dir, REVISION_ATTR, &actual, sizeof(actual), 0);
    for (size_t i=0; i<32; ++i) snprintf(hex+2*i, 3, "%02x", actual.content[i]);
    return true;
}

static int model_reply(char **body, int status, const char *json) {
    *body = strdup(json);
    return *body ? status : 500;
}
static const char io_error[] = "{\"detail\":\"internal server error\"}";
static const char cancelled_error[] = "{\"detail\":\"model operation cancelled\"}";
static const char busy_error[] = "{\"detail\":\"model directory is busy\"}";
static bool ascii_alnum(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9');
}
static bool model_name(const char *input, char out[65]) {
    size_t off, n;
    if (!input || !vr_management_trim_unicode_space(input, strlen(input), &off, &n) ||
        n == 0U || n > 64U || !ascii_alnum((unsigned char)input[off])) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)input[off + i];
        if (!ascii_alnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    memcpy(out, input + off, n);
    out[n] = '\0';
    return true;
}
static const char *whisper_root(void) {
    const char *raw = getenv("SUBTITLE_WHISPER_MODEL_DIR");
    return raw ? raw : "/models/whisper";
}
static int embedding_root(vr_db_pool *db, pthread_mutex_t *lane,
                          const atomic_bool *cancel, char **root) {
    if (!lane || pthread_mutex_lock(lane)) return 500;
    vr_db_transaction *tx = NULL;
    vr_db_result *rows = NULL;
    vr_json_document *cfg = NULL;
    char *base = NULL;
    vr_error error = {0};
    int status = 500;
    if (request_cancelled(cancel)) { status = 503; goto done; }
    if (!vr_db_transaction_begin(db, &tx, &error) ||
        !vr_db_transaction_query(tx, "SET LOCAL statement_timeout='3000ms'", 0, NULL, &rows, &error)) goto done;
    vr_db_result_free(rows); rows = NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'null'::jsonb)::text",
        0, NULL, &rows, &error)) goto done;
    size_t n = 0;
    const char *raw = vr_db_result_value(rows, 0, 0, &n);
    if (!raw || !vr_subtitle_translate_base_view_json(raw, n, &base, &error) ||
        !vr_json_parse(base, strlen(base), 4U * 1024U * 1024U, &cfg, &error)) goto done;
    const char *selected = NULL;
    n = 0;
    (void)vr_json_object_string(cfg, "rag_embedding_model_dir", &selected, &n);
    status = vr_subtitle_embedding_root_select(selected, n, NULL, 0, root);
done:
    vr_db_result_free(rows);
    if (tx && !vr_db_transaction_rollback_checked(tx)) status = 500;
    (void)pthread_mutex_unlock(lane);
    vr_json_document_free(cfg);
    free(base);
    if (status != 200) { free(*root); *root = NULL; }
    return status;
}
static int open_child(int parent, const char *name, int flags) {
    const struct open_how how = {
        .flags = (uint64_t)(unsigned int)(flags | O_NOFOLLOW | O_CLOEXEC),
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_XDEV | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS,
        .mode = (flags & O_CREAT) ? 0600U : 0U
    };
    return (int)syscall(SYS_openat2, parent, name, &how, sizeof(how));
}
static bool absent_or_same(int parent, const char *name, const struct stat *expected) {
    struct stat now;
    if (fstatat(parent, name, &now, AT_SYMLINK_NOFOLLOW)) return !expected && errno == ENOENT;
    return expected && now.st_dev == expected->st_dev && now.st_ino == expected->st_ino &&
        (now.st_mode & S_IFMT) == (expected->st_mode & S_IFMT);
}
static bool model_private_name(const char *kind, char out[64]) {
    unsigned char raw[16];
    if (!vr_crypto_random_bytes(raw, sizeof(raw))) return false;
    int n = snprintf(out, 64, ".videoroll-%s-", kind);
    if (n < 0 || (size_t)n + sizeof(raw)*2U >= 64U) return false;
    static const char hex[] = "0123456789abcdef";
    size_t j = (size_t)n;
    for (size_t i = 0; i < sizeof(raw); ++i) {
        out[j++] = hex[raw[i] >> 4U];
        out[j++] = hex[raw[i] & 15U];
    }
    out[j] = '\0';
    return true;
}
static int rename_model(int root, const char *old, const char *replacement, unsigned flags) {
    return (int)syscall(SYS_renameat2, root, old, root, replacement, flags);
}
/* Check directory identity again before unlinking and never cross mount
 * points, including bind mounts, or a symbolic link. Leaf symlinks are
 * unlinked as entries, which also handles normal cache symlinks. */
static bool model_purge(int parent, const char *name, int fd,
                        const struct stat *identity, unsigned depth) {
    if (depth > 64U || !absent_or_same(parent, name, identity)) return false;
    int read_fd = open_child(fd, ".", O_RDONLY | O_DIRECTORY);
    if (read_fd < 0) return false;
    DIR *dir = fdopendir(read_fd);
    if (!dir) { close(read_fd); return false; }
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) ok = false; break; }
        const char *leaf = entry->d_name;
        if (!strcmp(leaf, ".") || !strcmp(leaf, "..")) continue;
        struct stat child;
        if (fstatat(fd, leaf, &child, AT_SYMLINK_NOFOLLOW)) { ok = false; break; }
        if (S_ISDIR(child.st_mode)) {
            int sub = open_child(fd, leaf, O_RDONLY | O_DIRECTORY);
            struct stat actual;
            if (sub < 0 || fstat(sub, &actual) || actual.st_dev != child.st_dev ||
                actual.st_ino != child.st_ino || !model_purge(fd, leaf, sub, &child, depth + 1U)) ok = false;
            if (sub >= 0) close(sub);
        } else if (unlinkat(fd, leaf, 0)) ok = false;
        if (!ok) break;
    }
    if (closedir(dir)) ok = false;
    return ok && absent_or_same(parent, name, identity) && !unlinkat(parent, name, AT_REMOVEDIR);
}
static bool model_root_is_safe(int fd, const char *path) {
    struct stat root, slash, current;
    return !fstat(fd, &root) && !stat("/", &slash) && !stat(path, &current) &&
        (root.st_dev != slash.st_dev || root.st_ino != slash.st_ino) &&
        root.st_dev == current.st_dev && root.st_ino == current.st_ino &&
        (root.st_uid == geteuid() || root.st_uid == 0U) && !(root.st_mode & S_IWOTH);
}
int vr_subtitle_model_remove(vr_db_pool *db, pthread_mutex_t *lane, bool embedding,
    const char *input, const atomic_bool *cancel, char **body) {
    if (!body) return 500;
    *body = NULL;
    const char *gate_error = embedding ? "{\"detail\":\"conflict: V1 embedding model deletion disabled\"}" :
        "{\"detail\":\"conflict: V1 model deletion disabled\"}";
    if (embedding && !model_writes_enabled()) return model_reply(body, 409, gate_error);
    char name[65];
    if (!model_name(input, name)) return model_reply(body, 400, embedding ?
        "{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}" :
        "{\"detail\":\"invalid input: invalid model name\"}");
    if (!model_writes_enabled()) return model_reply(body, 409, gate_error);
    if (request_cancelled(cancel)) return model_reply(body, 503, cancelled_error);
    char *configured = NULL;
    if (embedding) {
        int rc = embedding_root(db, lane, cancel, &configured);
        if (rc != 200 || !configured) return model_reply(body, rc == 503 ? 503 : 500,
                                                         rc == 503 ? cancelled_error : io_error);
    }
    const char *path = embedding ? configured : whisper_root();
    int root = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const char *reply = io_error;
    int status = 500;
    if (root < 0) {
        if (embedding && errno == ENOENT) { status = 200; reply = "{\"deleted\":true}"; }
        goto done;
    }
    if (!model_root_is_safe(root, path)) goto done;
    if (flock(root, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) { status = 503; reply = busy_error; }
        goto done;
    }
    struct stat named, identity;
    if (fstatat(root, name, &named, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) {
            status = embedding ? 200 : 404;
            reply = embedding ? "{\"deleted\":true}" : "{\"detail\":\"resource not found: model not found\"}";
        }
        goto done;
    }
    if (!S_ISDIR(named.st_mode)) {
        status = 400;
        reply = embedding ? "{\"detail\":\"invalid input: embedding model must be a real directory\"}" :
            "{\"detail\":\"invalid input: model must be a real directory\"}";
        goto done;
    }
    int model = open_child(root, name, O_RDONLY | O_DIRECTORY);
    if (model < 0) goto done;
    char quarantine[64];
    if (request_cancelled(cancel)) { status = 503; reply = cancelled_error; }
    else if (!embedding && flock(model, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) { status = 503; reply = busy_error; }
    }
    else if (!fstat(model, &identity) && identity.st_ino == named.st_ino && identity.st_dev == named.st_dev &&
             model_root_is_safe(root, path) && absent_or_same(root, name, &identity) &&
             model_private_name("model-delete", quarantine) && !rename_model(root, name, quarantine, RENAME_NOREPLACE)) {
        /* Finish the admitted operation if the client drops its response. */
        if (model_purge(root, quarantine, model, &identity, 0) && !fsync(root)) {
            status = 200; reply = "{\"deleted\":true}";
        }
    }
    close(model);
done:
    if (root >= 0) close(root);
    free(configured);
    return model_reply(body, status, reply);
}

#define SNAPSHOT_REQUEST_MAX (2U * 1024U * 1024U)
#define SNAPSHOT_MANIFEST_MAX (32U * 1024U * 1024U)
#define SNAPSHOT_FILES_MAX 100000U
#define SNAPSHOT_BYTES_MAX (UINT64_C(512) * 1024U * 1024U * 1024U)
#define SNAPSHOT_SECONDS 3600

static int model_detail(char **body, int status, const char *detail) {
    vr_json_document *d = NULL;
    vr_error e = {0};
    size_t n;
    bool ok = vr_json_parse("{}", 2U, 2U, &d, &e) &&
        vr_json_object_set_string(d, "detail", detail, strlen(detail), &e) &&
        vr_json_write(d, body, &n, &e);
    vr_json_document_free(d);
    return ok ? status : 500;
}

static bool snapshot_extract(yyjson_val *doc, bool embedding, vr_snapshot_request_input *in,
                             vr_snapshot_text *dir) {
    static const char *const whisper_keys[] = {"engine", "model", "name", "revision", "force"};
    static const char *const embedding_keys[] = {"model", "name", "model_dir", "revision", "force"};
    const char *const *keys = embedding ? embedding_keys : whisper_keys;
    yyjson_val *values[5] = {0};
    if (yyjson_is_obj(doc)) {
        size_t i, n;
        yyjson_val *key, *value;
        yyjson_obj_foreach(doc, i, n, key, value) {
            for (size_t j = 0; j < 5U; ++j) {
                if (!yyjson_equals_str(key, keys[j])) continue;
                if (values[j]) return false;
                values[j] = value;
                break;
            }
        }
        if (!embedding && !values[1]) return false;
    } else if (yyjson_is_arr(doc)) {
        size_t n = yyjson_arr_size(doc);
        if (n < 4U || n > 5U) return false;
        for (size_t i = 0; i < n; ++i) values[i] = yyjson_arr_get(doc, i);
    } else return false;
    vr_snapshot_text fields[4] = {0};
    for (size_t i = 0; i < 4U; ++i) {
        yyjson_val *v = values[i];
        if (!v || (yyjson_is_null(v) && (embedding ? i != 0U : i >= 2U))) continue;
        if (!yyjson_is_str(v)) return false;
        fields[i] = (vr_snapshot_text){yyjson_get_str(v), yyjson_get_len(v)};
    }
    if (values[4] && !yyjson_is_bool(values[4])) return false;
    in->typed = true;
    in->embedding_wrapper = embedding;
    in->engine = embedding ? (vr_snapshot_text){0} : fields[0];
    in->model = fields[embedding ? 0U : 1U];
    in->name = fields[embedding ? 1U : 2U];
    in->revision = fields[3];
    in->force = yyjson_is_true(values[4]);
    *dir = embedding ? fields[2] : (vr_snapshot_text){0};
    return true;
}

static bool append_url(char *out, size_t capacity, size_t *used, const char *s,
                       bool encode, bool keep_slash) {
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        bool quoted = encode && !ascii_alnum(c) && c != '-' && c != '.' && c != '_' && c != '~' &&
            !(keep_slash && c == '/');
        if (capacity - *used <= (quoted ? 3U : 1U)) return false;
        if (quoted) {
            out[(*used)++] = '%'; out[(*used)++] = hex[c >> 4U]; out[(*used)++] = hex[c & 15U];
        } else out[(*used)++] = (char)c;
    }
    out[*used] = 0;
    return true;
}

static bool snapshot_url(const vr_snapshot_request_result *t, const char *file, char out[16384]) {
    size_t n = 0;
    return append_url(out, 16384U, &n, file ? "https://huggingface.co/" : "https://huggingface.co/api/models/", false, false) &&
        append_url(out, 16384U, &n, t->repo, true, true) &&
        append_url(out, 16384U, &n, file ? "/resolve/" : "/revision/", false, false) &&
        append_url(out, 16384U, &n, t->revision, true, false) &&
        (!file || (append_url(out, 16384U, &n, "/", false, false) &&
                   append_url(out, 16384U, &n, file, true, true)));
}

static bool snapshot_path(const char *p, size_t n) {
    if (!p || !n || n > 4096U || memchr(p, 0, n) || memchr(p, 92, n)) return false;
    for (int32_t i = 0; i < (int32_t)n;) {
        UChar32 c;
        U8_NEXT((const uint8_t *)p, i, (int32_t)n, c);
        if (c < 0 || c <= 31 || (c >= 127 && c <= 159)) return false;
    }
    size_t count = 0, start = 0;
    for (size_t end = 0; end <= n; ++end) {
        if (end < n && p[end] != '/') continue;
        size_t len = end - start;
        if (++count > 50U || !len || len > 255U ||
            (len == 1U && p[start] == '.') || (len == 2U && !memcmp(p + start, "..", 2U))) return false;
        start = end + 1U;
    }
    return true;
}

/* The configured root can reside on a separate mount. Open each configured
 * component without traversing links while creating a missing directory. */
static int create_model_root(const char *path) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    int fd = open(path[0] == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char *copy = strdup(path);
    if (fd < 0 || !copy) { if (fd >= 0) close(fd); free(copy); return -1; }
    char *next = NULL;
    for (char *part = strtok_r(copy, "/", &next); part; part = strtok_r(NULL, "/", &next)) {
        if (!strcmp(part, ".")) continue;
        int child = -1;
        if (!strcmp(part, "..")) errno = EINVAL;
        else if (!mkdirat(fd, part, 0755U) || errno == EEXIST)
            child = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        close(fd);
        fd = child;
        if (fd < 0) { errno = saved; break; }
    }
    free(copy);
    return fd;
}

static int model_open_output(int stage, const char *path, bool directory, bool overwrite) {
    int parent = open_child(stage, ".", O_RDONLY | O_DIRECTORY);
    if (parent < 0) return -1;
    const char *part = path, *slash;
    while ((slash = strchr(part, '/'))) {
        char component[256];
        size_t n = (size_t)(slash - part);
        memcpy(component, part, n);
        component[n] = 0;
        int child = -1;
        if (!mkdirat(parent, component, 0755U)) {
            if (!fsync(parent)) child = open_child(parent, component, O_RDONLY | O_DIRECTORY);
        } else if (errno == EEXIST) child = open_child(parent, component, O_RDONLY | O_DIRECTORY);
        close(parent);
        if (child < 0) return -1;
        parent = child;
        part = slash + 1;
    }
    int fd = -1;
    if (directory) {
        if (!mkdirat(parent, part, 0755U) || errno == EEXIST)
            fd = open_child(parent, part, O_RDONLY | O_DIRECTORY);
    } else {
        fd = open_child(parent, part, O_WRONLY | O_CREAT | (overwrite ? 0 : O_EXCL));
    }
    if (fd >= 0 && fsync(parent)) { close(fd); fd = -1; }
    close(parent);
    return fd;
}

int vr_model_proxy_read(vr_db_pool *db, pthread_mutex_t *lane, const atomic_bool *cancel, char **proxy) {
    *proxy = NULL;
    if (!db || (lane && pthread_mutex_lock(lane))) return 500;
    vr_db_transaction *tx = NULL;
    vr_db_result *rows = NULL;
    vr_error e = {0};
    int status = 500;
    if (request_cancelled(cancel)) { status = 503; goto done; }
    if (!vr_db_transaction_begin(db, &tx, &e) ||
        !vr_db_transaction_query(tx, "SET LOCAL statement_timeout='3000ms'", 0, NULL, &rows, &e)) goto done;
    vr_db_result_free(rows); rows = NULL;
    if (!vr_db_transaction_query(tx, "SET LOCAL lock_timeout='250ms'", 0, NULL, &rows, &e)) goto done;
    vr_db_result_free(rows); rows = NULL;
    /* Read a bounded projection without materializing unrelated provider settings. */
    if (!vr_db_transaction_query(tx,
        "WITH setting AS (SELECT value_json->'model_download_proxy' AS value "
        "FROM app_settings WHERE key='subtitle.asr'), "
        "proxy AS (SELECT CASE WHEN jsonb_typeof(value)='string' THEN value#>>'{}' END AS text FROM setting) "
        "SELECT octet_length(text)>8192, CASE WHEN octet_length(text)<=8192 THEN text END FROM proxy",
        0, NULL, &rows, &e)) goto done;
    size_t count = vr_db_result_rows(rows);
    if (!count) { status = 200; goto done; }
    if (count != 1U || vr_db_result_columns(rows) != 2U) goto done;
    size_t n = 0;
    const char *over = vr_db_result_value(rows, 0, 0, &n);
    if (over && n == 1U && *over == 't') { status = 400; goto done; }
    if (vr_db_result_is_null(rows, 0, 1)) { status = 200; goto done; }
    const char *value = vr_db_result_value(rows, 0, 1, &n);
    size_t off, len;
    if (!value || n > 8192U || memchr(value, 0, n) ||
        !vr_management_trim_unicode_space(value, n, &off, &len)) { status = 400; goto done; }
    if (!len) { status = 200; goto done; }
    *proxy = strndup(value + off, len);
    status = *proxy ? 200 : 500;
done:
    vr_db_result_free(rows);
    if (tx && !vr_db_transaction_rollback_checked(tx)) status = 500;
    if (lane) (void)pthread_mutex_unlock(lane);
    return status;
}

bool vr_model_proxy_valid(const char *proxy) {
    if (!proxy || !*proxy) return true;
    if (strnlen(proxy, 8193U) > 8192U) return false;
    for (const unsigned char *p = (const unsigned char *)proxy; *p; ++p)
        if (*p <= 32U || *p >= 127U || *p == 92U) return false;
    CURLU *u = curl_url();
    char *scheme = NULL, *host = NULL, *path = NULL, *part = NULL, *prefixed = NULL;
    bool explicit_scheme = strstr(proxy, "://") != NULL;
    if (!explicit_scheme && asprintf(&prefixed, "http://%s", proxy) < 0) prefixed = NULL;
    const char *url = explicit_scheme ? proxy : prefixed;
    bool ok = u && url && curl_url_set(u, CURLUPART_URL, url, CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK &&
        curl_url_get(u, CURLUPART_SCHEME, &scheme, 0U) == CURLUE_OK &&
        (!strcmp(scheme, "http") || !strcmp(scheme, "https") || !strcmp(scheme, "socks4") ||
         !strcmp(scheme, "socks4a") || !strcmp(scheme, "socks5") || !strcmp(scheme, "socks5h")) &&
        curl_url_get(u, CURLUPART_HOST, &host, 0U) == CURLUE_OK && *host &&
        curl_url_get(u, CURLUPART_PATH, &path, 0U) == CURLUE_OK && !strcmp(path, "/") &&
        curl_url_get(u, CURLUPART_QUERY, &part, 0U) == CURLUE_NO_QUERY &&
        curl_url_get(u, CURLUPART_FRAGMENT, &part, 0U) == CURLUE_NO_FRAGMENT;
    curl_free(scheme); curl_free(host); curl_free(path); curl_free(part);
    if (u) curl_url_cleanup(u);
    if (prefixed) { vr_crypto_clear(prefixed, strlen(prefixed)); free(prefixed); }
    return ok;
}

static int64_t snapshot_ms(void) {
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) ? -1 : (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool snapshot_live(const atomic_bool *cancel, int64_t deadline) {
    int64_t now = snapshot_ms();
    return !request_cancelled(cancel) && now >= 0 && now < deadline;
}

typedef struct { const atomic_bool *cancel; int64_t deadline; } install_control;
static bool install_guard(void *ctx, vr_error *error) {
    const install_control *control = ctx;
    (void)error;
    return snapshot_live(control->cancel, control->deadline);
}
static bool install_revision(int dir, const atomic_bool *cancel, int64_t deadline) {
    char hex[65]; vr_error error={0};
    install_control control={cancel,deadline};
    return vr_model_revision(dir, true, install_guard, &control, hex, &error);
}

/* Redirects can reach only the fixed Hub origin and its storage hosts.
 * Never reattach a bearer token after leaving the Hub origin. */
static bool snapshot_origin(const char *url, bool *official) {
    static const char *const cdn[] = {"cdn-lfs.huggingface.co", "cdn-lfs.hf.co", "cdn-lfs-us-1.hf.co",
        "cdn-lfs-eu-1.hf.co", "cdn-lfs-us-2.hf.co", "cas-bridge.xethub.hf.co"};
    *official = false;
    if (!url || strnlen(url, 16384U) >= 16384U || strncmp(url, "https://", 8U) || strchr(url, '#')) return false;
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p)
        if (*p <= 32U || *p >= 127U || *p == 92U) return false;
    const char *host = url + 8U;
    size_t n = strcspn(host, "/?");
    if (strlen("huggingface.co") == n && !memcmp(host, "huggingface.co", n)) { *official = true; return true; }
    for (size_t i = 0; i < sizeof(cdn) / sizeof(*cdn); ++i)
        if (strlen(cdn[i]) == n && !memcmp(host, cdn[i], n)) return true;
    return false;
}

curl_socket_t vr_model_public_socket(void *data, curlsocktype purpose, struct curl_sockaddr *addr) {
    unsigned required = data ? *(const unsigned *)data : 443U;
    vr_catalog_address ip = {0};
    if (purpose != CURLSOCKTYPE_IPCXN || addr->socktype != SOCK_STREAM) return CURL_SOCKET_BAD;
    if (addr->family == AF_INET && addr->addrlen == sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *v = (const struct sockaddr_in *)&addr->addr;
        if (required && ntohs(v->sin_port) != required) return CURL_SOCKET_BAD;
        ip.family = 4U; memcpy(ip.bytes, &v->sin_addr, 4U);
    } else if (addr->family == AF_INET6 && addr->addrlen == sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *v = (const struct sockaddr_in6 *)&addr->addr;
        if (v->sin6_scope_id || (required && ntohs(v->sin6_port) != required)) return CURL_SOCKET_BAD;
        ip.family = 6U; memcpy(ip.bytes, &v->sin6_addr, 16U);
    } else return CURL_SOCKET_BAD;
    return vr_catalog_public(&ip) ? socket(addr->family, addr->socktype | SOCK_CLOEXEC, addr->protocol) : CURL_SOCKET_BAD;
}

typedef struct {
    int fd;
    char *text;
    uint64_t used, limit;
    int status;
    long response;
    size_t header_bytes, discarded;
    int64_t deadline;
    const atomic_bool *cancel;
} snapshot_sink;

static size_t snapshot_header(char *p, size_t size, size_t count, void *arg) {
    snapshot_sink *s = arg;
    if (size && count > SIZE_MAX / size) return 0;
    size_t n = size * count;
    if (n > 128U * 1024U - s->header_bytes || !snapshot_live(s->cancel, s->deadline)) return 0;
    s->header_bytes += n;
    if (n >= 12U && !memcmp(p, "HTTP/", 5U)) {
        const char *sp = memchr(p, ' ', n);
        if (!sp || (size_t)(p + n - sp) < 4U) return 0;
        s->response = 0;
        for (size_t i = 1U; i <= 3U; ++i) {
            if (sp[i] < '0' || sp[i] > '9') return 0;
            s->response = s->response * 10 + sp[i] - '0';
        }
    }
    return n;
}

static size_t snapshot_write(char *p, size_t size, size_t count, void *arg) {
    snapshot_sink *s = arg;
    if (size && count > SIZE_MAX / size) return 0;
    size_t n = size * count;
    if (!snapshot_live(s->cancel, s->deadline)) return 0;
    /* Discard a bounded redirect/error response body without writing it. */
    if (s->response != 200L) {
        if (n > 65536U - s->discarded) return 0;
        s->discarded += n;
        return n;
    }
    if (n > s->limit - s->used) { s->status = 413; return 0; }
    if (s->fd < 0) memcpy(s->text + (size_t)s->used, p, n);
    else for (size_t at = 0; at < n;) {
        if (!snapshot_live(s->cancel, s->deadline)) return 0;
        ssize_t wrote = write(s->fd, p + at, n - at);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) { s->status = 500; return 0; }
        at += (size_t)wrote;
    }
    s->used += n;
    return n;
}

static int snapshot_progress(void *arg, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    snapshot_sink *s = arg;
    return !snapshot_live(s->cancel, s->deadline);
}

static void wipe_string(char *p) {
    if (p) { vr_crypto_clear(p, strlen(p)); free(p); }
}

static int snapshot_get(const char *url, const char *proxy, const char *token, snapshot_sink *s) {
    int64_t now = snapshot_ms();
    if (now < 0 || now >= s->deadline) return 503;
    int64_t saved_deadline = s->deadline;
    if (s->deadline - now > 600000) s->deadline = now + 600000;
    int status = 502;
    bool left_origin = false;
    char *next = strdup(url);
    for (unsigned hop = 0; hop <= 10U && next; ++hop) {
        bool official;
        if (!snapshot_live(s->cancel, s->deadline) || !snapshot_origin(next, &official)) break;
        left_origin = left_origin || !official;
        CURL *curl = curl_easy_init();
        if (!curl) { status = 500; break; }
        s->header_bytes = 0U;
        s->discarded = 0U;
        s->response = 0L;
        s->status = 0;
        now = snapshot_ms();
        if (now < 0 || now >= s->deadline) { curl_easy_cleanup(curl); break; }
        long request_ms = (long)(s->deadline - now);
        long connect_ms = request_ms < 15000L ? request_ms : 15000L;
        char *redirect = NULL, *new_url = NULL;
        long code = 0L;
#define SNAP_OPT(key, value) do { if (curl_easy_setopt(curl, key, value) != CURLE_OK) goto hop_done; } while (0)
        SNAP_OPT(CURLOPT_URL, next);
        SNAP_OPT(CURLOPT_PROTOCOLS_STR, "https");
        SNAP_OPT(CURLOPT_FOLLOWLOCATION, 0L);
        SNAP_OPT(CURLOPT_PROXY, proxy ? proxy : "");
        SNAP_OPT(CURLOPT_NOPROXY, proxy ? "" : "*");
        SNAP_OPT(CURLOPT_HTTPPROXYTUNNEL, 1L);
        SNAP_OPT(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
        if (!proxy) {
            SNAP_OPT(CURLOPT_OPENSOCKETFUNCTION, vr_model_public_socket);
        }
        SNAP_OPT(CURLOPT_SSL_VERIFYPEER, 1L);
        SNAP_OPT(CURLOPT_SSL_VERIFYHOST, 2L);
        SNAP_OPT(CURLOPT_PROXY_SSL_VERIFYPEER, 1L);
        SNAP_OPT(CURLOPT_PROXY_SSL_VERIFYHOST, 2L);
        SNAP_OPT(CURLOPT_NOSIGNAL, 1L);
        SNAP_OPT(CURLOPT_TIMEOUT_MS, request_ms);
        SNAP_OPT(CURLOPT_CONNECTTIMEOUT_MS, connect_ms);
        SNAP_OPT(CURLOPT_USERAGENT, "videoroll/model-store");
        SNAP_OPT(CURLOPT_NOPROGRESS, 0L);
        SNAP_OPT(CURLOPT_XFERINFOFUNCTION, snapshot_progress);
        SNAP_OPT(CURLOPT_XFERINFODATA, s);
        SNAP_OPT(CURLOPT_HEADERFUNCTION, snapshot_header);
        SNAP_OPT(CURLOPT_HEADERDATA, s);
        SNAP_OPT(CURLOPT_WRITEFUNCTION, snapshot_write);
        SNAP_OPT(CURLOPT_WRITEDATA, s);
        if (!left_origin && token && *token) {
            SNAP_OPT(CURLOPT_HTTPAUTH, (long)CURLAUTH_BEARER);
            SNAP_OPT(CURLOPT_XOAUTH2_BEARER, token);
        }
        CURLcode result = curl_easy_perform(curl);
        if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) != CURLE_OK) goto hop_done;
        if (result == CURLE_OK && code == 200L && s->response == 200L) status = 200;
        else if (s->status) status = s->status;
        else if ((result == CURLE_OK || result == CURLE_WRITE_ERROR) && hop < 10U &&
            (code == 301L || code == 302L || code == 303L || code == 307L || code == 308L) &&
            curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect) == CURLE_OK && redirect) {
            new_url = strndup(redirect, 16384U);
            if (!new_url) status = 500;
        }
hop_done:
        curl_easy_cleanup(curl);
        wipe_string(next);
        next = new_url;
    }
#undef SNAP_OPT
    wipe_string(next);
    if (!snapshot_live(s->cancel, saved_deadline)) status = 503;
    s->deadline = saved_deadline;
    return status;
}

static bool model_receipt(const char *root, const char *name, uint64_t bytes, char **body) {
    char *path = NULL;
    if (asprintf(&path, "%s%s%s", root, root[strlen(root) - 1U] == '/' ? "" : "/", name) < 0) return false;
    vr_json_document *d = NULL;
    vr_error e = {0};
    size_t n;
    bool ok = vr_json_parse("{}", 2U, 2U, &d, &e) &&
        vr_json_object_set_string(d, "name", name, strlen(name), &e) &&
        vr_json_object_set_string(d, "path", path, strlen(path), &e) &&
        vr_json_object_set_u64(d, "size_bytes", bytes, &e) && vr_json_write(d, body, &n, &e);
    free(path);
    vr_json_document_free(d);
    return ok;
}

static bool commit_sha(yyjson_val *v) {
    if (!yyjson_is_str(v) || yyjson_get_len(v) != 40U) return false;
    const char *s = yyjson_get_str(v);
    return strspn(s, "0123456789abcdefABCDEF") == 40U;
}

int vr_subtitle_model_download(vr_db_pool *db, pthread_mutex_t *lane, bool embedding,
    const char *request, size_t length, const atomic_bool *cancel, char **body, bool *plain) {
    if (!body || !plain) return 500;
    *body = NULL;
    *plain = false;
    if (length > SNAPSHOT_REQUEST_MAX) return model_detail(body, 413, "model download request exceeds bound");
    if (request_cancelled(cancel)) return model_reply(body, 503, cancelled_error);
    yyjson_doc *json = request ? yyjson_read(request, length, YYJSON_READ_NUMBER_AS_RAW) : NULL;
    if (!json) {
        *plain = true;
        return model_reply(body, 400, "Failed to parse the request body as JSON");
    }
    vr_snapshot_request_input in = {0};
    vr_snapshot_text model_dir = {0};
    char *configured = NULL, *proxy = NULL, *manifest = NULL;
    yyjson_doc *catalog = NULL;
    int root = -1, stage = -1, existing = -1;
    char temporary[64] = {0};
    struct stat created = {0}, previous = {0};
    bool stage_owned = false, installed = false;
    const char *detail = NULL;
    int status = 500;
    if (!snapshot_extract(yyjson_doc_get_root(json), embedding, &in, &model_dir)) {
        yyjson_doc_free(json);
        *plain = true;
        return model_reply(body, 422, "Failed to deserialize the JSON body into the target type");
    }
    if (embedding) {
        status = embedding_root(db, lane, cancel, &configured);
        if (status != 200 || !configured) { if (status == 200) status = 500; goto done; }
        in.prior_wrapper_qualified = true;
    }
    in.gate = model_writes_enabled() ? (vr_snapshot_text){"true", 4U} : (vr_snapshot_text){"false", 5U};
    vr_snapshot_request_result target = vr_snapshot_request_tuple(&in);
    if (!target.ready) {
        if (target.status) {
            status = model_detail(body, (int)target.status, target.detail);
        } else {
            status = 400;
            detail = "invalid input: invalid model download request";
        }
        goto done;
    }
    if (embedding && model_dir.data) {
        size_t off, n;
        if (!vr_management_trim_unicode_space(model_dir.data, model_dir.len, &off, &n) ||
            (n && (model_dir.len != strlen(configured) || memcmp(model_dir.data, configured, model_dir.len)))) {
            status = 400;
            detail = "invalid input: model_dir must match the configured embedding model directory";
            goto done;
        }
    }
    yyjson_doc_free(json); json = NULL;
    const char *path = embedding ? configured : whisper_root();
    status = 500;
    if (!strncmp(target.name, ".videoroll-model-", 17U)) {
        status = 400; detail = "invalid input: reserved model name"; goto done;
    }
    if (request_cancelled(cancel)) { status = 503; goto done; }
    root = create_model_root(path);
    if (root < 0 || !model_root_is_safe(root, path)) goto done;
    if (flock(root, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) { status = 503; detail = "model directory is busy"; }
        goto done;
    }
    struct stat identity;
    if (!fstatat(root, target.name, &identity, AT_SYMLINK_NOFOLLOW)) {
        if (!target.force) { status = 502; goto done; }
        if (!S_ISDIR(identity.st_mode)) { status = 400; detail = "invalid input: model must be a real directory"; goto done; }
        existing = open_child(root, target.name, O_RDONLY | O_DIRECTORY);
        if (existing < 0 || fstat(existing, &previous) || previous.st_ino != identity.st_ino || previous.st_dev != identity.st_dev) goto done;
    } else if (errno != ENOENT) goto done;
    vr_error error = {0};
    if (!vr_curl_runtime_init(&error)) goto done;
    status = vr_model_proxy_read(db, lane, cancel, &proxy);
    if (status != 200 || !vr_model_proxy_valid(proxy)) {
        if (status == 200) status = 400;
        if (status == 400) detail = "invalid input: model download proxy invalid";
        goto done;
    }
    const char *token = getenv("HF_TOKEN");
    if (!token) token = getenv("HUGGING_FACE_HUB_TOKEN");
    if (token) {
        size_t n = strnlen(token, 8193U);
        if (n > 8192U || strcspn(token, "\r\n") != n) { status = 500; goto done; }
    }
    char url[16384];
    int64_t now = snapshot_ms();
    status = 500;
    if (now < 0 || !snapshot_url(&target, NULL, url)) goto done;
    int64_t deadline = now + (int64_t)SNAPSHOT_SECONDS * 1000;
    manifest = malloc(SNAPSHOT_MANIFEST_MAX);
    if (!manifest) goto done;
    snapshot_sink manifest_sink = {.fd = -1, .text = manifest, .limit = SNAPSHOT_MANIFEST_MAX,
                                   .deadline = deadline, .cancel = cancel};
    status = snapshot_get(url, proxy, token, &manifest_sink);
    if (status == 413) detail = "payload too large: Hugging Face manifest exceeds bound";
    if (status != 200) goto done;
    catalog = yyjson_read(manifest, (size_t)manifest_sink.used, 0U);
    free(manifest); manifest = NULL;
    yyjson_val *info = catalog ? yyjson_doc_get_root(catalog) : NULL;
    yyjson_val *siblings = yyjson_obj_get(info, "siblings");
    if (!yyjson_is_arr(siblings)) { status = 502; goto done; }
    if (yyjson_arr_size(siblings) > SNAPSHOT_FILES_MAX) {
        status = 413; detail = "payload too large: Hugging Face model has too many files"; goto done;
    }
    /* If the manifest identifies a specific revision, keep every file on
     * that revision even if the requested branch moves during transfer. */
    yyjson_val *sha = yyjson_obj_get(info, "sha");
    if (commit_sha(sha)) memcpy(target.revision, yyjson_get_str(sha), 41U);
    uint64_t planned = 0;
    size_t i, n;
    yyjson_val *file;
    yyjson_arr_foreach(siblings, i, n, file) {
        yyjson_val *name = yyjson_obj_get(file, "rfilename");
        yyjson_val *size = yyjson_obj_get(file, "size");
        if (!snapshot_path(yyjson_get_str(name), yyjson_get_len(name))) {
            status = 400; detail = "invalid input: invalid Hugging Face repository or file path"; goto done;
        }
        if (size && !yyjson_is_null(size) && !yyjson_is_uint(size)) { status = 502; goto done; }
        uint64_t bytes = yyjson_get_uint(size);
        if (bytes > SNAPSHOT_BYTES_MAX - planned) {
            status = 413; detail = "payload too large: model snapshot exceeds 512 GiB"; goto done;
        }
        planned += bytes;
    }
    status = 500;
    if (!model_private_name("model-stage", temporary) || mkdirat(root, temporary, 0700U)) goto done;
    stage = open_child(root, temporary, O_RDONLY | O_DIRECTORY);
    if (stage < 0 || fstat(stage, &created)) goto done;
    stage_owned = true;
    uint64_t total = 0;
    yyjson_arr_foreach(siblings, i, n, file) {
        if (!snapshot_live(cancel, deadline)) { status = 503; goto done; }
        const char *name = yyjson_get_str(yyjson_obj_get(file, "rfilename"));
        if (!snapshot_url(&target, name, url)) goto done;
        int fd = model_open_output(stage, name, false, false);
        if (fd < 0) goto done;
        snapshot_sink sink = {.fd = fd, .limit = SNAPSHOT_BYTES_MAX - total, .deadline = deadline, .cancel = cancel};
        int rc = snapshot_get(url, proxy, token, &sink);
        if (rc == 200 && (fchmod(fd, 0644U) || fsync(fd))) rc = 500;
        if (close(fd) && rc == 200) rc = 500;
        if (rc != 200) {
            status = rc;
            if (rc == 413) detail = "payload too large: model snapshot exceeds 512 GiB";
            goto done;
        }
        uint64_t expected = yyjson_get_uint(yyjson_obj_get(file, "size"));
        if (yyjson_is_uint(yyjson_obj_get(file, "size")) && sink.used != expected) { status = 502; goto done; }
        total += sink.used;
    }
    if (!snapshot_live(cancel, deadline)) { status = 503; goto done; }
    if (!embedding && !install_revision(stage, cancel, deadline)) {
        if (!snapshot_live(cancel, deadline)) status = 503;
        goto done;
    }
    if (!snapshot_live(cancel, deadline)) { status = 503; goto done; }
    /* Readers can start during staging. Only exclude them at publication. */
    if (!embedding && existing >= 0 && flock(existing, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) { status = 503; detail = "model directory is busy"; }
        goto done;
    }
    if (!model_receipt(path, target.name, total, body) || fchmod(stage, 0755U) || fsync(stage) ||
        !model_root_is_safe(root, path) || !absent_or_same(root, temporary, &created) ||
        !absent_or_same(root, target.name, existing >= 0 ? &previous : NULL) ||
        rename_model(root, temporary, target.name, existing >= 0 ? RENAME_EXCHANGE : RENAME_NOREPLACE)) {
        free(*body); *body = NULL;
        goto done;
    }
    installed = true;
    if (fsync(root)) { free(*body); *body = NULL; goto done; }
    status = 200;
done:
    if (stage_owned && !installed) (void)model_purge(root, temporary, stage, &created, 0U);
    if (installed && existing >= 0) (void)model_purge(root, temporary, existing, &previous, 0U);
    if (stage >= 0) close(stage);
    if (existing >= 0) close(existing);
    if (root >= 0) close(root);
    wipe_string(proxy);
    free(configured);
    free(manifest);
    yyjson_doc_free(catalog);
    yyjson_doc_free(json);
    if (*body) return status;
    if (detail) return model_detail(body, status, detail);
    return model_reply(body, status, status == 502 ? "{\"detail\":\"upstream temporarily unavailable\"}" :
        status == 503 ? cancelled_error : io_error);
}

#define MODEL_ZIP_OUTPUT_MAX UINT64_C(42949672960)
#define MODEL_ZIP_ENTRY_MAX UINT64_C(100000)
#define MODEL_ZIP_DIRECTORY_MAX UINT64_C(67108864)

struct vr_model_upload {
    int root, spool, read_fd;
    const char *path;
    char name[65];
    uint64_t bytes;
    const atomic_bool *cancel;
};

static const char upload_invalid[] = "invalid input: invalid ZIP archive or member";
static const char upload_exists[] = "invalid input: model already exists; delete it first";
static const char upload_cancelled[] = "model upload cancelled";
static const char upload_io[] = "internal server error";
static const char upload_size[] = "payload too large: zip uncompressed size too large (max 42949672960 bytes)";
static const char upload_count[] = "payload too large: zip contains too many entries (max 100000)";

bool vr_model_upload_name(const char *input, char out[65]) { return model_name(input, out); }
bool vr_model_upload_enabled(void) { return model_writes_enabled(); }

void vr_model_upload_close(vr_model_upload *upload) {
    if (!upload) return;
    if (upload->spool >= 0) close(upload->spool);
    if (upload->read_fd >= 0) close(upload->read_fd);
    if (upload->root >= 0) close(upload->root);
    free(upload);
}

int vr_model_upload_open(const char *name, const atomic_bool *cancel,
                         vr_model_upload **out, const char **detail) {
    *detail = upload_io;
    vr_model_upload *upload = calloc(1, sizeof(*upload));
    if (!upload) return 500;
    upload->root = upload->spool = upload->read_fd = -1;
    upload->path = whisper_root();
    upload->cancel = cancel;
    int status = 500;
    if (!model_name(name, upload->name)) { status = 400; *detail = "invalid input: invalid model name"; goto done; }
    if (!model_writes_enabled()) { status = 409; *detail = "conflict: V1 model upload disabled"; goto done; }
    if (request_cancelled(cancel)) { status = 503; *detail = upload_cancelled; goto done; }
    upload->root = create_model_root(upload->path);
    if (upload->root < 0 || !model_root_is_safe(upload->root, upload->path)) goto done;
    struct stat dest;
    if (!fstatat(upload->root, upload->name, &dest, AT_SYMLINK_NOFOLLOW)) {
        status = 400; *detail = upload_exists; goto done;
    }
    if (errno != ENOENT) goto done;
    char temporary[64];
    if (!model_private_name("model-upload", temporary)) goto done;
    upload->spool = open_child(upload->root, temporary, O_WRONLY | O_CREAT | O_EXCL);
    if (upload->spool < 0) goto done;
    struct stat writer, reader;
    upload->read_fd = open_child(upload->root, temporary, O_RDONLY | O_NONBLOCK);
    bool same = upload->read_fd >= 0 && !fstat(upload->spool, &writer) &&
        !fstat(upload->read_fd, &reader) && S_ISREG(reader.st_mode) &&
        writer.st_dev == reader.st_dev && writer.st_ino == reader.st_ino;
    /* Keep two pinned descriptors and remove the private name before receiving bytes. */
    if (fstat(upload->spool, &writer) || !absent_or_same(upload->root, temporary, &writer) ||
        unlinkat(upload->root, temporary, 0) || !same) goto done;
    *out = upload;
    return 200;
done:
    vr_model_upload_close(upload);
    return status;
}

static bool model_write_all(int fd, const unsigned char *p, size_t n) {
    while (n) {
        ssize_t step = write(fd, p, n);
        if (step < 0 && errno == EINTR) continue;
        if (step <= 0) return false;
        p += (size_t)step;
        n -= (size_t)step;
    }
    return true;
}

int vr_model_upload_write(vr_model_upload *upload, const void *data, size_t n, const char **detail) {
    if (request_cancelled(upload->cancel)) { *detail = upload_cancelled; return 503; }
    if ((uint64_t)n > VR_MODEL_ZIP_WIRE_MAX - upload->bytes) {
        *detail = "payload too large: model zip too large: max 21474836480 bytes";
        return 413;
    }
    if (!model_write_all(upload->spool, data, n)) { *detail = upload_io; return 500; }
    upload->bytes += n;
    return 200;
}

static uint16_t zip_u16(const unsigned char *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8U));
}
static uint32_t zip_u32(const unsigned char *p) {
    return (uint32_t)zip_u16(p) | ((uint32_t)zip_u16(p + 2U) << 16U);
}
static uint64_t zip_u64(const unsigned char *p) {
    return (uint64_t)zip_u32(p) | ((uint64_t)zip_u32(p + 4U) << 32U);
}
static bool zip_read_at(int fd, uint64_t at, unsigned char *data, size_t n) {
    while (n) {
        ssize_t got = pread(fd, data, n, (off_t)at);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        at += (uint64_t)got;
        data += (size_t)got;
        n -= (size_t)got;
    }
    return true;
}

/* Bound directory memory and entry count before libzip indexes an uploaded file. */
static int zip_check_directory(vr_model_upload *upload, uint64_t *count, const char **detail) {
    unsigned char tail[65535U + 22U];
    size_t n = upload->bytes < sizeof(tail) ? (size_t)upload->bytes : sizeof(tail);
    uint64_t base = upload->bytes - n;
    int fd = upload->read_fd;
    *detail = upload_invalid;
    if (n < 22U || !zip_read_at(fd, base, tail, n)) return 400;
    const unsigned char *end_record = NULL;
    for (size_t i = n - 22U + 1U; i-- > 0U;) {
        if (zip_u32(tail + i) == UINT32_C(0x06054b50) && zip_u16(tail + i + 20U) == n - i - 22U) {
            end_record = tail + i;
            break;
        }
    }
    if (!end_record || zip_u16(end_record + 4U) || zip_u16(end_record + 6U) ||
        zip_u16(end_record + 8U) != zip_u16(end_record + 10U)) return 400;
    uint64_t end = base + (uint64_t)(end_record - tail);
    uint64_t entries = zip_u16(end_record + 10U), length = zip_u32(end_record + 12U);
    uint64_t start = zip_u32(end_record + 16U);
    unsigned char locator[20];
    if (end >= sizeof(locator) && zip_read_at(fd, end - sizeof(locator), locator, sizeof(locator)) &&
        zip_u32(locator) == UINT32_C(0x07064b50)) {
        unsigned char record[56];
        uint64_t offset = zip_u64(locator + 8U), locator_at = end - sizeof(locator);
        if (zip_u32(locator + 4U) || zip_u32(locator + 16U) != 1U || offset > locator_at ||
            locator_at - offset < sizeof(record) || !zip_read_at(fd, offset, record, sizeof(record)) ||
            zip_u32(record) != UINT32_C(0x06064b50) || zip_u64(record + 4U) != locator_at - offset - 12U ||
            zip_u32(record + 16U) || zip_u32(record + 20U) ||
            zip_u64(record + 24U) != zip_u64(record + 32U)) return 400;
        entries = zip_u64(record + 32U);
        length = zip_u64(record + 40U);
        start = zip_u64(record + 48U);
        end = offset;
    }
    if (entries > MODEL_ZIP_ENTRY_MAX) { *detail = upload_count; return 413; }
    if (length > MODEL_ZIP_DIRECTORY_MAX) { *detail = "payload too large: ZIP directory exceeds 64 MiB"; return 413; }
    if (start > end || length != end - start) return 400;
    uint64_t at = start;
    for (uint64_t i = 0; i < entries; ++i) {
        unsigned char entry[46], raw[4096];
        if (request_cancelled(upload->cancel)) { *detail = upload_cancelled; return 503; }
        if (end - at < sizeof(entry) || !zip_read_at(fd, at, entry, sizeof(entry)) ||
            zip_u32(entry) != UINT32_C(0x02014b50)) return 400;
        size_t name = zip_u16(entry + 28U);
        size_t span = sizeof(entry) + name + zip_u16(entry + 30U) + zip_u16(entry + 32U);
        if (!name || name > sizeof(raw) || (uint64_t)span > end - at ||
            !zip_read_at(fd, at + sizeof(entry), raw, name) || memchr(raw, 0, name)) return 400;
        at += span;
    }
    if (at != end) return 400;
    *count = entries;
    return 200;
}

static bool zip_member_info(zip_t *archive, uint64_t i, char relative[4097], bool *dir, zip_stat_t *info) {
    zip_uint8_t os;
    zip_uint32_t attr;
    const char *name = zip_get_name(archive, i, 0);
    if (!name || zip_file_get_external_attributes(archive, i, 0, &os, &attr)) return false;
    size_t n = strnlen(name, 4097U);
    if (!n || n > 4096U) return false;
    for (size_t j = 0; j < n; ++j) relative[j] = name[j] == '\\' ? '/' : name[j];
    *dir = relative[n - 1U] == '/';
    if (*dir) while (n && relative[n - 1U] == '/') --n;
    relative[n] = '\0';
    mode_t type = os == ZIP_OPSYS_UNIX ? (mode_t)(attr >> 16U) & S_IFMT : 0U;
    if ((type && type != (*dir ? S_IFDIR : S_IFREG)) || !snapshot_path(relative, n)) return false;
    zip_stat_init(info);
    const zip_uint64_t needed = ZIP_STAT_SIZE | ZIP_STAT_ENCRYPTION_METHOD;
    return !zip_stat_index(archive, i, 0, info) && (info->valid & needed) == needed &&
        info->encryption_method == ZIP_EM_NONE && (!*dir || !info->size);
}

static int zip_copy_member(vr_model_upload *upload, zip_t *archive, uint64_t index,
                           int fd, uint64_t size, const char **detail) {
    zip_file_t *member = zip_fopen_index(archive, index, 0);
    if (!member) { *detail = upload_invalid; return 400; }
    unsigned char buffer[128U * 1024U];
    uint64_t total = 0;
    int status = 200;
    for (;;) {
        if (request_cancelled(upload->cancel)) { status = 503; *detail = upload_cancelled; break; }
        zip_int64_t got = zip_fread(member, buffer, sizeof(buffer));
        if (got < 0 || (uint64_t)got > size - total) { status = 400; *detail = upload_invalid; break; }
        if (!got) break; /* Read through EOF for libzip's checksum verification. */
        if (!model_write_all(fd, buffer, (size_t)got)) { status = 500; *detail = upload_io; break; }
        total += (uint64_t)got;
    }
    if ((zip_fclose(member) || total != size) && status == 200) { status = 400; *detail = upload_invalid; }
    return status;
}

int vr_model_upload_install(vr_model_upload *upload, char **body, const char **detail) {
    *body = NULL;
    *detail = upload_io;
    int sync_status = fsync(upload->spool);
    int close_status = close(upload->spool);
    upload->spool = -1;
    if (sync_status || close_status) return 500;
    uint64_t count = 0;
    int status = zip_check_directory(upload, &count, detail);
    if (status != 200) return status;
    int fd = fcntl(upload->read_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) { *detail = upload_io; return 500; }
    int zip_error = 0;
    zip_t *archive = zip_fdopen(fd, ZIP_CHECKCONS, &zip_error);
    if (!archive) { close(fd); *detail = upload_invalid; return 400; }
    char relative[4097], staging[64];
    uint64_t expected = 0, logical = 0;
    int stage = -1;
    struct stat staged;
    bool installed = false, stage_owned = false;
    if (zip_get_num_entries(archive, 0) != (zip_int64_t)count) { status = 400; goto done; }
    for (uint64_t i = 0; i < count; ++i) {
        bool directory;
        zip_stat_t entry;
        if (request_cancelled(upload->cancel)) { status = 503; *detail = upload_cancelled; goto done; }
        if (!zip_member_info(archive, i, relative, &directory, &entry)) { status = 400; goto done; }
        if (!directory) {
            if (entry.size > MODEL_ZIP_OUTPUT_MAX - expected) { status = 413; *detail = upload_size; goto done; }
            expected += entry.size;
        }
    }
    status = 500;
    *detail = upload_io;
    if (!model_private_name("model-stage", staging) || mkdirat(upload->root, staging, 0700U)) goto done;
    stage = open_child(upload->root, staging, O_RDONLY | O_DIRECTORY);
    if (stage < 0 || fstat(stage, &staged)) goto done;
    stage_owned = true;
    for (uint64_t i = 0; i < count; ++i) {
        bool directory;
        zip_stat_t entry;
        if (request_cancelled(upload->cancel)) { status = 503; *detail = upload_cancelled; goto done; }
        if (!zip_member_info(archive, i, relative, &directory, &entry)) { status = 400; *detail = upload_invalid; goto done; }
        int member = model_open_output(stage, relative, directory, true);
        if (member < 0) {
            if (errno == EISDIR || errno == ENOTDIR || errno == ELOOP) { status = 400; *detail = upload_invalid; }
            goto done;
        }
        int rc = 200;
        if (!directory) {
            struct stat previous;
            if (fstat(member, &previous) || !S_ISREG(previous.st_mode) || previous.st_size < 0 ||
                ftruncate(member, 0)) { rc = 500; *detail = upload_io; }
            else rc = zip_copy_member(upload, archive, i, member, entry.size, detail);
            if (rc == 200) {
                logical = logical - (uint64_t)previous.st_size + entry.size;
                if (fchmod(member, 0644U) || fsync(member)) { rc = 500; *detail = upload_io; }
            }
        }
        if (close(member) && rc == 200) { rc = 500; *detail = upload_io; }
        if (rc != 200) { status = rc; goto done; }
    }
    if (!install_revision(stage, upload->cancel, INT64_MAX)) {
        if (request_cancelled(upload->cancel)) { status = 503; *detail = upload_cancelled; }
        goto done;
    }
    if (flock(upload->root, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) { status = 503; *detail = "model directory is busy"; }
        goto done;
    }
    if (request_cancelled(upload->cancel)) { status = 503; *detail = upload_cancelled; goto done; }
    if (!model_receipt(upload->path, upload->name, logical, body) || fchmod(stage, 0755U) || fsync(stage) ||
        !model_root_is_safe(upload->root, upload->path) || !absent_or_same(upload->root, staging, &staged)) goto done;
    if (rename_model(upload->root, staging, upload->name, RENAME_NOREPLACE)) {
        if (errno == EEXIST) { status = 400; *detail = upload_exists; }
        goto done;
    }
    installed = true;
    if (!fsync(upload->root)) status = 200;
done:
    if (status != 200) { free(*body); *body = NULL; }
    if (stage_owned && !installed) (void)model_purge(upload->root, staging, stage, &staged, 0U);
    if (stage >= 0) close(stage);
    zip_discard(archive);
    return status;
}
