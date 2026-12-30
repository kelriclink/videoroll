#define _GNU_SOURCE

#include "videoroll/storage_integrity.h"
#include "videoroll/db.h"
#include "videoroll/storage.h"
#include "yyjson.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <linux/openat2.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct {
    const char *after, *directory;
    size_t limit;
    uint64_t budget;
} audit_options;

/* Limit each source before merging. The opaque cursor may itself be an
 * invalid storage key. Only the filesystem stage validates keys as paths. */
static const char page_sql[] =
    "WITH keys AS ( "
    "  SELECT storage_key FROM ( "
    "    (SELECT storage_key FROM storage_objects "
    "     WHERE ($1::text IS NULL OR storage_key COLLATE \"C\" > $1 COLLATE \"C\") "
    "     ORDER BY storage_key COLLATE \"C\" LIMIT $2) "
    "    UNION "
    "    (SELECT DISTINCT storage_key COLLATE \"C\" FROM assets "
    "     WHERE ($1::text IS NULL OR storage_key COLLATE \"C\" > $1 COLLATE \"C\") ORDER BY 1 LIMIT $2) "
    "    UNION "
    "    (SELECT DISTINCT storage_key COLLATE \"C\" FROM subtitles "
    "     WHERE ($1::text IS NULL OR storage_key COLLATE \"C\" > $1 COLLATE \"C\") ORDER BY 1 LIMIT $2) "
    "  ) merged ORDER BY storage_key COLLATE \"C\" LIMIT $2 "
    ") SELECT k.storage_key,m.hash,m.size,m.hash_count,m.size_count,o.state "
    "FROM keys k LEFT JOIN storage_objects o ON o.storage_key=k.storage_key "
    "CROSS JOIN LATERAL ( "
    "  SELECT min(hash) AS hash,min(size) AS size,count(DISTINCT lower(hash)) AS hash_count, "
    "         count(DISTINCT size) AS size_count "
    "  FROM (SELECT NULLIF(o.checksum_sha256,'') AS hash,o.size_bytes AS size "
    "        UNION ALL SELECT NULLIF(a.sha256,''),a.size_bytes FROM assets a WHERE a.storage_key=k.storage_key) metadata "
    ") m ORDER BY k.storage_key COLLATE \"C\"";

static const char candidates_sql[] =
    "SELECT key FROM json_array_elements_text($1::json) AS k(key) "
    "WHERE NOT EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=k.key) "
    "AND NOT EXISTS(SELECT 1 FROM assets WHERE storage_key=k.key) "
    "AND NOT EXISTS(SELECT 1 FROM subtitles WHERE storage_key=k.key) "
    "AND NOT EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=k.key) "
    "AND NOT EXISTS(SELECT 1 FROM app_settings WHERE starts_with(app_settings.key,'storage.pending_delete.') "
    "               AND value_json->>'storage_key'=k.key) ORDER BY key COLLATE \"C\"";

static bool snapshot(vr_db_pool *db, const audit_options *opts, const char *candidates,
                     vr_db_result **rows, vr_db_result **unregistered) {
    vr_error error;
    vr_db_transaction *tx = NULL;
    vr_db_result *isolation = NULL, *timeout = NULL;
    char count[16];
    (void)snprintf(count, sizeof(count), "%zu", opts->limit + 1);
    const char *params[] = {opts->after, count};
    if (!vr_db_transaction_begin_read_only(db, &tx, &error)) return false;
    bool ok = vr_db_transaction_query(tx, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ",
                                      0, NULL, &isolation, &error) &&
              vr_db_transaction_query(tx, "SELECT set_config('row_security','off',true),"
                                          "set_config('statement_timeout','15s',true)", 0, NULL, &timeout, &error) &&
              vr_db_transaction_query(tx, page_sql, 2, params, rows, &error) &&
              vr_db_transaction_query(tx, candidates_sql, 1, &candidates, unregistered, &error);
    vr_db_result_free(isolation);
    vr_db_result_free(timeout);
    if (ok) return vr_db_transaction_commit(tx, &error);
    vr_db_transaction_rollback(tx);
    return false;
}

/* Pin the configured root once, reject symlinks even in its ancestors, and
 * resolve everything else beneath it. O_PATH lets us classify the leaf
 * without opening a FIFO, device or symlink for reading. Fail closed if
 * the kernel does not support these resolution constraints. */
static int pin(int parent, const char *path, bool directory) {
    struct open_how how = {
        .flags = O_CLOEXEC | O_NOFOLLOW | (directory ? O_RDONLY | O_DIRECTORY : O_PATH),
        .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS
    };
    if (parent != AT_FDCWD) {
        if (!vr_storage_key_valid(path, strlen(path))) { errno = EINVAL; return -1; }
        how.resolve |= RESOLVE_BENEATH;
    }
    return (int)syscall(SYS_openat2, parent, path, &how, sizeof(how));
}

static const char *io_status(int cause) {
    if (cause == ENOENT) return "missing";
    if (cause == EINVAL || cause == ELOOP || cause == ENOTDIR || cause == EXDEV) return "unsafe_path";
    return "inspection_error";
}

static bool scan_directory(int root, const audit_options *opts, yyjson_mut_doc *doc,
                           yyjson_mut_val *keys, bool *truncated) {
    if (!opts->directory) return true;
    int fd = pin(root, opts->directory, true);
    if (fd < 0) return false;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return false; }
    size_t seen = 0;
    bool ok = false;
    for (;;) {
        errno = 0;
        struct dirent *item = readdir(dir);
        if (!item) { ok = errno == 0; break; }
        const char *name = item->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        /* Bound raw entries, not just the regular files we keep. */
        if (seen++ == opts->limit) { *truncated = true; ok = true; break; }
        const char *suffix = strrchr(name, '.');
        if (suffix && (!strcmp(suffix, ".part") || !strcmp(suffix, ".partial"))) continue;
        char key[1025];
        int n = snprintf(key, sizeof(key), "%s/%s", opts->directory, name);
        if (n < 0 || (size_t)n >= sizeof(key) || !vr_storage_key_valid(key, (size_t)n)) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) break;
        if (S_ISREG(st.st_mode) && !yyjson_mut_arr_add_strcpy(doc, keys, key)) break;
    }
    return closedir(dir) == 0 && ok;
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec &&
           a->st_nlink == b->st_nlink;
}

/* Charge the initial size, not bytes until EOF: the writer may grow or
 * truncate the inode while we read it. Never reopen the untrusted name
 * for data, and check both the inode and its binding before reporting. */
static const char *hash_file(int root, const char *key, int pinned, const struct stat *before,
                             const char *expected, char hex[65]) {
    char proc[64];
    (void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", pinned);
    int fd = open(proc, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return io_status(errno);
    const char *status = "inspection_error";
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    struct stat after, current;
    unsigned char buf[65536], digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    uint64_t left = (uint64_t)before->st_size;
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) goto done;
    while (left) {
        ssize_t n = read(fd, buf, left < sizeof(buf) ? (size_t)left : sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { status = io_status(errno); goto done; }
        if (!n) { status = "changed_during_scan"; goto done; }
        if (EVP_DigestUpdate(ctx, buf, (size_t)n) != 1) goto done;
        left -= (uint64_t)n;
    }
    if (fstat(fd, &after) != 0) { status = io_status(errno); goto done; }
    int check = pin(root, key, false);
    if (check < 0) { status = io_status(errno); goto done; }
    int rc = fstat(check, &current);
    close(check);
    if (rc != 0) goto done;
    if (!same_file(before, &after) || !same_file(before, &current)) {
        status = "changed_during_scan";
        goto done;
    }
    if (EVP_DigestFinal_ex(ctx, digest, &length) != 1 || length != 32) goto done;
    for (size_t i = 0; i < length; ++i) (void)snprintf(hex + 2*i, 3, "%02x", digest[i]);
    status = !strcasecmp(expected, hex) ? "verified" : "checksum_mismatch";
done:
    EVP_MD_CTX_free(ctx);
    close(fd);
    return status;
}

typedef struct {
    const char *key, *hash, *state;
    bool conflict, has_size;
    int64_t expected_size, actual_size;
    char digest[65];
} entry;

static const char *inspect_key(int root, entry *item, uint64_t *budget) {
    if (item->state && strcmp(item->state, "live")) return "registry_not_live";
    if (item->conflict) return "metadata_conflict";
    if (item->expected_size < 0 || (item->hash && (strlen(item->hash) != 64 ||
        strspn(item->hash, "0123456789abcdefABCDEF") != 64))) return "invalid_metadata";
    int fd = pin(root, item->key, false);
    if (fd < 0) return io_status(errno);
    struct stat st;
    const char *status;
    if (fstat(fd, &st) != 0) status = io_status(errno);
    else if (!S_ISREG(st.st_mode)) status = "not_regular_file";
    else {
        item->actual_size = st.st_size;
        if (item->has_size && item->expected_size != st.st_size) status = "size_mismatch";
        else if (!item->hash) status = "present_no_checksum";
        else if ((uint64_t)st.st_size > *budget) status = "hash_deferred";
        else {
            *budget -= (uint64_t)st.st_size;
            status = hash_file(root, item->key, fd, &st, item->hash, item->digest);
        }
    }
    close(fd);
    return status;
}

static bool append_entry(yyjson_mut_doc *doc, yyjson_mut_val *entries, yyjson_mut_val *counts,
                         const entry *item, const char *status) {
    yyjson_mut_val *count = yyjson_mut_obj_get(counts, status);
    if (count) {
        if (!yyjson_mut_set_uint(count, yyjson_mut_get_uint(count) + 1)) return false;
    } else if (!yyjson_mut_obj_add_uint(doc, counts, status, 1)) return false;
    yyjson_mut_val *obj = yyjson_mut_arr_add_obj(doc, entries);
    return obj && yyjson_mut_obj_add_str(doc, obj, "key", item->key) &&
           yyjson_mut_obj_add_str(doc, obj, "status", status) &&
           (item->state ? yyjson_mut_obj_add_str(doc, obj, "registry_state", item->state)
                        : yyjson_mut_obj_add_null(doc, obj, "registry_state")) &&
           (item->has_size ? yyjson_mut_obj_add_sint(doc, obj, "expected_size", item->expected_size)
                           : yyjson_mut_obj_add_null(doc, obj, "expected_size")) &&
           (item->actual_size < 0 || yyjson_mut_obj_add_sint(doc, obj, "actual_size", item->actual_size)) &&
           (!*item->digest || yyjson_mut_obj_add_strcpy(doc, obj, "actual_sha256", item->digest));
}

static char *report_page(int root, const audit_options *opts, yyjson_mut_doc *doc, bool truncated,
                         vr_db_result *rows, vr_db_result *unregistered) {
    yyjson_mut_val *report = yyjson_mut_obj(doc);
    yyjson_mut_val *entries = yyjson_mut_obj_add_arr(doc, report, "entries");
    yyjson_mut_val *counts = yyjson_mut_obj_add_obj(doc, report, "counts");
    yyjson_mut_val *keys = yyjson_mut_obj_add_arr(doc, report, "unregistered_candidates");
    if (!report || !entries || !counts || !keys) return NULL;
    for (size_t i = 0; i < vr_db_result_rows(unregistered); ++i) {
        if (!yyjson_mut_arr_add_str(doc, keys, vr_db_result_value(unregistered, i, 0, NULL))) return NULL;
    }
    uint64_t budget = opts->budget;
    size_t n = vr_db_result_rows(rows);
    const char *next = NULL;
    for (size_t i = 0; i < n && i < opts->limit; ++i) {
        const char *size = vr_db_result_value(rows, i, 2, NULL);
        entry item = {
            .key = vr_db_result_value(rows, i, 0, NULL),
            .hash = vr_db_result_value(rows, i, 1, NULL),
            .state = vr_db_result_value(rows, i, 5, NULL),
            .has_size = size != NULL,
            .expected_size = size ? strtoll(size, NULL, 10) : 0,
            .actual_size = -1,
            .conflict = strtoll(vr_db_result_value(rows, i, 3, NULL), NULL, 10) > 1 ||
                        strtoll(vr_db_result_value(rows, i, 4, NULL), NULL, 10) > 1
        };
        if (!item.key) return NULL;
        const char *status = inspect_key(root, &item, &budget);
        if (!append_entry(doc, entries, counts, &item, status)) return NULL;
        if (n > opts->limit) next = item.key;
    }
    if (!yyjson_mut_obj_add_bool(doc, report, "read_only", true) ||
        !yyjson_mut_obj_add_bool(doc, report, "directory_truncated", truncated) ||
        !yyjson_mut_obj_add_uint(doc, report, "hash_bytes_budget_used", opts->budget - budget) ||
        !(next ? yyjson_mut_obj_add_str(doc, report, "next_after", next)
               : yyjson_mut_obj_add_null(doc, report, "next_after"))) return NULL;
    return yyjson_mut_val_write(report, YYJSON_WRITE_PRETTY, NULL);
}

static char *audit(const char *url, int root, const audit_options *opts) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *keys = yyjson_mut_arr(doc);
    bool truncated = false;
    vr_db_pool *db = NULL;
    vr_db_result *rows = NULL, *unregistered = NULL;
    vr_error error;
    char *report = NULL, *candidates = NULL;
    /* Neither directory traversal nor file inspection holds a transaction. */
    if (keys && scan_directory(root, opts, doc, keys, &truncated))
        candidates = yyjson_mut_val_write(keys, 0, NULL);
    if (candidates && vr_db_pool_open(url, 1, 10, &db, &error) &&
        snapshot(db, opts, candidates, &rows, &unregistered))
        report = report_page(root, opts, doc, truncated, rows, unregistered);
    free(candidates);
    yyjson_mut_doc_free(doc);
    vr_db_result_free(rows);
    vr_db_result_free(unregistered);
    if (db) vr_db_pool_close(db);
    return report;
}

static bool parse_options(int argc, char **argv, audit_options *opts) {
    static const char *const names[] = {"--after", "--directory", "--limit", "--max-hash-mib"};
    const char *args[4] = {0};
    for (int i = 2; i < argc; ++i) {
        size_t len = strcspn(argv[i], "=");
        size_t j = 0;
        while (j < 4 && (len != strlen(names[j]) || strncmp(names[j], argv[i], len))) ++j;
        if (j == 4 || args[j]) return false;
        if (argv[i][len]) args[j] = argv[i] + len + 1;
        else if (++i < argc && argv[i][0] != '-') args[j] = argv[i];
        else return false;
    }
    opts->after = args[0];
    opts->directory = args[1];
    int64_t limit = 100;
    uint64_t mib = 256;
    for (size_t i = 2; i < 4; ++i) {
        const char *arg = args[i];
        if (!arg) continue;
        const char *digits = arg + (*arg == '+' || (i == 2 && *arg == '-'));
        if (!*digits || digits[strspn(digits, "0123456789")]) return false;
        errno = 0;
        if (i == 2) limit = strtoll(arg, NULL, 10);
        else mib = strtoull(arg, NULL, 10);
        if (errno) return false;
    }
    opts->limit = limit < 1 ? 1 : limit > 500 ? 500 : (size_t)limit;
    opts->budget = (mib > 10240 ? 10240 : mib) * 1024 * 1024;
    return true;
}

int vr_storage_integrity_audit(int argc, char **argv) {
    audit_options opts;
    bool help = argc == 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h"));
    if (help || !parse_options(argc, argv, &opts)) {
        fprintf(help ? stdout : stderr, "Usage: %s storage-integrity-audit [--after KEY] "
                "[--limit N] [--max-hash-mib N] [--directory KEY]\n", argv[0]);
        return help ? 0 : 2;
    }
    const char *url = getenv("DATABASE_URL");
    const char *path = getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if (!url || !*url || !path || !*path) {
        fprintf(stderr, "storage-integrity-audit: DATABASE_URL and VIDEOROLL_V2_STORAGE_ROOT are required\n");
        return 1;
    }
    int root = pin(AT_FDCWD, path, true);
    char *report = root < 0 ? NULL : audit(url, root, &opts);
    if (root >= 0) close(root);
    if (!report) {
        fprintf(stderr, "storage-integrity-audit: cannot inspect storage or read registry snapshot\n");
        return 1;
    }
    bool ok = puts(report) != EOF && fflush(stdout) == 0;
    free(report);
    return ok ? 0 : 1;
}
