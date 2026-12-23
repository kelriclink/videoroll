#define _POSIX_C_SOURCE 200809L
#include "videoroll/workdir_maintenance.h"
#include "videoroll/json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>

#define WORKDIR_MAX_DIRS 20000U
#define WORKDIR_MAX_JSON (64U * 1024U * 1024U)
#define WORKDIR_MAX_ENTRIES 1000000U
#define WORKDIR_MAX_DEPTH 128U
#define WORKDIR_SCAN_SECONDS 15

typedef struct {
    char *json;
    size_t length, capacity, count, visited;
    const atomic_bool *cancelled;
    struct timespec deadline;
} scan_result;

static bool append(scan_result *scan, const char *text, size_t length) {
    if (length > WORKDIR_MAX_JSON - scan->length) return false;
    const size_t required = scan->length + length + 1U;
    if (required > scan->capacity) {
        size_t capacity = scan->capacity ? scan->capacity : 4096U;
        while (capacity < required) capacity *= 2U;
        char *grown = realloc(scan->json, capacity);
        if (grown == NULL) return false;
        scan->json = grown;
        scan->capacity = capacity;
    }
    memcpy(scan->json + scan->length, text, length);
    scan->length += length;
    scan->json[scan->length] = '\0';
    return true;
}

static bool later(struct timespec a, struct timespec b) {
    return a.tv_sec > b.tv_sec ||
           (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
}

/* Bounds are defensive C runtime limits, not permission to delete anything.
 * A scan interrupted mid-tree is an error, never a partial reclaimable view. */
static bool scan_active(const scan_result *scan) {
    struct timespec now;
    return (scan->cancelled == NULL || !atomic_load(scan->cancelled)) &&
           clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
           !later(now, scan->deadline);
}

static bool visit(scan_result *scan) {
    if (scan->visited >= WORKDIR_MAX_ENTRIES || !scan_active(scan)) return false;
    ++scan->visited;
    return true;
}

/* Rust scan_tree excludes symlinks and counts only regular file sizes.
 * Open nested directories relative to the held fd without following links. */
static bool scan_tree(scan_result *scan, unsigned int depth, int fd,
                      const struct stat *metadata, uint64_t *size,
                      struct timespec *latest) {
    if (depth > WORKDIR_MAX_DEPTH || !scan_active(scan)) {
        close(fd);
        return false;
    }
    if (later(metadata->st_mtim, *latest)) *latest = metadata->st_mtim;
    DIR *directory = fdopendir(fd);
    if (directory == NULL) { close(fd); return false; }
    bool okay = true;
    while (okay) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL) { okay = errno == 0 && scan_active(scan); break; }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (!visit(scan)) { okay = false; break; }
        struct stat meta;
        if (fstatat(dirfd(directory), entry->d_name, &meta, AT_SYMLINK_NOFOLLOW) != 0) {
            okay = false;
            break;
        }
        if (S_ISLNK(meta.st_mode)) continue;
        if (later(meta.st_mtim, *latest)) *latest = meta.st_mtim;
        if (S_ISREG(meta.st_mode)) {
            if (meta.st_size < 0) { okay = false; break; }
            const uint64_t bytes = (uint64_t)meta.st_size;
            *size = UINT64_MAX - *size < bytes ? UINT64_MAX : *size + bytes;
        } else if (S_ISDIR(meta.st_mode)) {
            const int child = openat(dirfd(directory), entry->d_name,
                                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) { okay = false; break; }
            struct stat held;
            if (fstat(child, &held) != 0) { close(child); okay = false; break; }
            okay = scan_tree(scan, depth + 1U, child, &held, size, latest);
        }
    }
    closedir(directory);
    return okay;
}

/* Rust's PathBuf::to_string_lossy emits replacement characters for invalid
 * bytes. Preserve valid byte sequences and avoid invalid JSON strings. */
static char *lossy_utf8(const char *bytes) {
    const size_t length = strlen(bytes);
    if (length > INT32_MAX || length > (SIZE_MAX - 1U) / 3U) return NULL;
    char *text = malloc(length * 3U + 1U);
    if (text == NULL) return NULL;
    size_t used = 0U;
    int32_t i = 0;
    while (i < (int32_t)length) {
        const int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)bytes, i, (int32_t)length, cp);
        if (cp < 0) {
            memcpy(text + used, "\xef\xbf\xbd", 3U);
            used += 3U;
        } else {
            const size_t count = (size_t)(i - start);
            memcpy(text + used, bytes + start, count);
            used += count;
        }
    }
    text[used] = '\0';
    return text;
}

static bool canonical_uuid(const char *name, char result[37]) {
    const size_t n = strlen(name);
    const char *inner = name;
    bool hyphenated = n != 32U;
    if (n == 38U && name[0] == '{' && name[37] == '}') inner = name + 1U;
    else if (n == 45U && strncasecmp(name, "urn:uuid:", 9U) == 0) inner = name + 9U;
    else if (n != 32U && n != 36U) return false;
    size_t pos = 0U;
    for (size_t i = 0U; i < 36U; ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            result[i] = '-';
            if (hyphenated && inner[pos++] != '-') return false;
            continue;
        }
        char c = inner[pos++];
        if (c >= 'A' && c <= 'F') c = (char)(c + ('a' - 'A'));
        if (!((c >= 'a' && c <= 'f') || (c >= '0' && c <= '9'))) return false;
        result[i] = c;
    }
    result[36] = '\0';
    return true;
}

/* Chrono serializes UTC with AutoSi precision and the trailing Z. */
static bool timestamp(struct timespec time, char output[40]) {
    struct tm utc;
    if (gmtime_r(&time.tv_sec, &utc) == NULL) return false;
    if (strftime(output, 40U, "%Y-%m-%dT%H:%M:%S", &utc) == 0U) return false;
    const size_t used = strlen(output);
    const long nanos = time.tv_nsec;
    if (nanos == 0L) (void)snprintf(output + used, 40U - used, "Z");
    else if (nanos % 1000000L == 0L)
        (void)snprintf(output + used, 40U - used, ".%03ldZ", nanos / 1000000L);
    else if (nanos % 1000L == 0L)
        (void)snprintf(output + used, 40U - used, ".%06ldZ", nanos / 1000L);
    else (void)snprintf(output + used, 40U - used, ".%09ldZ", nanos);
    return true;
}

static long long grace_seconds(void) {
    const char *value = getenv("WORKDIR_RECENT_GRACE_SECONDS");
    if (value == NULL || *value == '\0') return 900LL;
    const char *digit = value;
    if (*digit == '+' || *digit == '-') ++digit;
    if (*digit == '\0') return 900LL;
    for (; *digit; ++digit) if (*digit < '0' || *digit > '9') return 900LL;
    errno = 0;
    const long long seconds = strtoll(value, NULL, 10);
    if (errno != 0) return 900LL;
    return seconds < 0LL ? 0LL : seconds > 86400LL ? 86400LL : seconds;
}

static bool record(scan_result *scan, const char *kind, const char *name,
                   uint64_t size, struct timespec latest) {
    char *owner = lossy_utf8(name);
    char *path = NULL, *json = NULL;
    size_t json_length = 0U;
    vr_json_document *doc = NULL;
    vr_error error;
    char date[40], uuid[37];
    bool okay = false;
    if (owner == NULL || !timestamp(latest, date)) goto done;
    const size_t path_length = strlen(kind) + 1U + strlen(owner);
    path = malloc(path_length + 1U);
    if (path == NULL) goto done;
    (void)snprintf(path, path_length + 1U, "%s/%s", kind, owner);
    if (!vr_json_parse("{}", 2U, 2U, &doc, &error) ||
        !vr_json_object_set_string(doc, "kind", kind, strlen(kind), &error) ||
        !vr_json_object_set_string(doc, "owner_id", owner, strlen(owner), &error) ||
        !vr_json_object_set_string(doc, "rel_path", path, path_length, &error) ||
        !vr_json_object_set_string(doc, "modified_at", date, strlen(date), &error) ||
        !vr_json_object_set_u64(doc, "size_bytes", size, &error)) goto done;
    if (canonical_uuid(owner, uuid)) {
        if (!vr_json_object_set_string(doc, "owner_uuid", uuid, 36U, &error)) goto done;
    } else if (!vr_json_object_set_null(doc, "owner_uuid", &error)) goto done;
    if (!vr_json_write(doc, &json, &json_length, &error)) goto done;
    if (scan->count && !append(scan, ",", 1U)) goto done;
    if (!append(scan, json, json_length)) goto done;
    ++scan->count;
    okay = true;
done:
    vr_json_document_free(doc);
    free(owner); free(path); free(json);
    return okay;
}

static bool scan_kind(scan_result *scan, int root_fd, const char *kind) {
    struct stat meta;
    if (fstatat(root_fd, kind, &meta, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISDIR(meta.st_mode)) return true;
    const int fd = openat(root_fd, kind, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    DIR *directory = fdopendir(fd);
    if (directory == NULL) { close(fd); return false; }
    bool okay = true;
    while (okay) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL) { okay = errno == 0 && scan_active(scan); break; }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (!visit(scan)) { okay = false; break; }
        struct stat child;
        if (fstatat(dirfd(directory), entry->d_name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
            okay = false; break;
        }
        if (!S_ISDIR(child.st_mode)) continue;
        if (scan->count >= WORKDIR_MAX_DIRS) { okay = false; break; }
        const int child_fd = openat(dirfd(directory), entry->d_name,
                                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd < 0) { okay = false; break; }
        if (fstat(child_fd, &child) != 0) { close(child_fd); okay = false; break; }
        uint64_t size = 0U;
        struct timespec latest = child.st_mtim;
        okay = scan_tree(scan, 1U, child_fd, &child, &size, &latest) &&
               record(scan, kind, entry->d_name, size, latest);
    }
    closedir(directory);
    return okay;
}

static bool scan_disk(const char *root, scan_result *scan) {
    if (!scan_active(scan) || !append(scan, "[", 1U)) return false;
    struct stat meta;
    if (stat(root, &meta) != 0) return append(scan, "]", 1U);
    if (lstat(root, &meta) != 0 || !S_ISDIR(meta.st_mode)) return false;
    const int fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    const bool okay = scan_kind(scan, fd, "subtitle") &&
                      scan_kind(scan, fd, "render") &&
                      scan_kind(scan, fd, "youtube");
    close(fd);
    return okay && scan_active(scan) && append(scan, "]", 1U);
}

/* Legacy job state plus native workflows and live per-task download leases
 * protect an otherwise terminal work directory. A single parametrized,
 * read-only query avoids an unbounded per-directory SQL fan-out. */
static const char classify_sql[] =
    "WITH disk AS (SELECT * FROM jsonb_to_recordset($2::jsonb) AS d("
    "kind text, owner_id text, rel_path text, size_bytes numeric, modified_at text,"
    "owner_uuid uuid)), jobs AS ("
    "SELECT d.*,d.modified_at::timestamptz >= statement_timestamp()-($3::bigint*interval '1 second') AS recent,"
    "CASE WHEN d.kind='youtube' THEN d.owner_uuid"
    " WHEN d.kind='subtitle' THEN s.task_id ELSE r.task_id END AS task_id,"
    "CASE WHEN d.kind='subtitle' THEN lower(s.status::text)"
    " WHEN d.kind='render' THEN lower(r.status::text) END AS job_status "
    "FROM disk d LEFT JOIN subtitle_jobs s ON d.kind='subtitle' AND s.id=d.owner_uuid"
    " LEFT JOIN render_jobs r ON d.kind='render' AND r.id=d.owner_uuid),"
    "states AS (SELECT j.*, EXISTS(SELECT 1 FROM tasks t WHERE t.id=j.task_id) AS task_exists,"
    "(EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=j.task_id AND s.status::text IN('queued','running'))"
    " OR EXISTS(SELECT 1 FROM render_jobs r WHERE r.task_id=j.task_id AND r.status::text IN('queued','running'))"
    " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=j.task_id AND w.state IN('running','paused','unknown'))"
    " OR EXISTS(SELECT 1 FROM operation_inbox o WHERE o.operation_key='youtube-download:'||j.task_id::text"
    " AND o.status='processing' AND o.lease_until>now())) AS active FROM jobs j),"
    "classified AS (SELECT kind,owner_id,rel_path,size_bytes,modified_at,task_id,"
    "CASE WHEN kind='youtube' THEN NOT active AND NOT recent"
    " WHEN job_status IS NOT NULL THEN job_status NOT IN ('queued','running') AND NOT active"
    " ELSE NOT recent END AS reclaimable,"
    "CASE WHEN kind='youtube' THEN CASE"
    " WHEN owner_uuid IS NULL THEN CASE WHEN recent THEN 'recent invalid youtube temp directory'"
    " ELSE 'invalid youtube task directory name' END"
    " WHEN active THEN 'task active'"
    " WHEN NOT task_exists THEN CASE WHEN recent THEN 'recent unknown youtube temp directory'"
    " ELSE 'youtube task missing' END"
    " WHEN recent THEN 'recent youtube temp directory' ELSE 'youtube temp directory idle' END"
    " ELSE CASE WHEN job_status IN ('queued','running') THEN kind||' job active ('||job_status||')'"
    " WHEN job_status IS NOT NULL THEN CASE WHEN active THEN 'task active' ELSE kind||' job '||job_status END"
    " WHEN owner_uuid IS NULL THEN CASE WHEN recent THEN 'recent invalid '||kind||' directory'"
    " ELSE 'invalid '||kind||' job directory name' END"
    " ELSE CASE WHEN recent THEN 'recent unknown '||kind||' job directory'"
    " ELSE kind||' job missing' END END END AS reason FROM states)"
    "SELECT jsonb_build_object('work_dir',$1::text,'scanned_dirs',count(*),"
    "'total_bytes',COALESCE(sum(size_bytes),0),'reclaimable_dirs',count(*) FILTER (WHERE reclaimable),"
    "'reclaimable_bytes',COALESCE(sum(size_bytes) FILTER (WHERE reclaimable),0),"
    "'deleted_dirs',0,'deleted_bytes',0,'deleted_paths','[]'::jsonb,'errors','[]'::jsonb,"
    "'entries',COALESCE(jsonb_agg(to_jsonb(c) ORDER BY reclaimable DESC,size_bytes DESC,rel_path COLLATE \"C\"),'[]'::jsonb))::text"
    " FROM classified c";

bool vr_workdir_maintenance_json(vr_db_pool *database, const atomic_bool *cancelled,
                                 char **response, vr_error *error) {
    const char *root = getenv("VIDEOROLL_V2_WORK_DIR");
    if (root == NULL) root = getenv("WORK_DIR");
    if (root == NULL) root = "/tmp/videoroll";
    scan_result scan = {.cancelled = cancelled};
    char grace[32];
    (void)snprintf(grace, sizeof(grace), "%lld", grace_seconds());
    char *root_text = lossy_utf8(root);
    vr_db_result *result = NULL;
    vr_db_transaction *transaction = NULL;
    bool okay = false;
    *response = NULL;
    if (clock_gettime(CLOCK_MONOTONIC, &scan.deadline) != 0) goto done;
    scan.deadline.tv_sec += WORKDIR_SCAN_SECONDS;
    if (root_text == NULL || !scan_disk(root, &scan)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "workdir scan failed");
        goto done;
    }
    /* The Rust empty scan returns directly, with no job query. Preserve
     * this behavior even when a database outage follows authentication. */
    if (scan.count == 0U) {
        static const char empty[] =
            "{\"scanned_dirs\":0,\"total_bytes\":0,\"reclaimable_dirs\":0,"
            "\"reclaimable_bytes\":0,\"deleted_dirs\":0,\"deleted_bytes\":0,"
            "\"deleted_paths\":[],\"errors\":[],\"entries\":[]}";
        vr_json_document *doc = NULL;
        size_t length = 0U;
        okay = vr_json_parse(empty, sizeof(empty)-1U, sizeof(empty)-1U, &doc, error) &&
               vr_json_object_set_string(doc, "work_dir", root_text, strlen(root_text), error) &&
               vr_json_write(doc, response, &length, error);
        vr_json_document_free(doc);
        goto done;
    }
    const char *params[] = {root_text, scan.json, grace};
    if (!scan_active(&scan) || !vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, "SET LOCAL statement_timeout='10s'", 0,
                                 NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!scan_active(&scan) ||
        !vr_db_transaction_query(transaction, classify_sql, 3, params, &result, error) ||
        vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) goto done;
    if (cancelled != NULL && atomic_load(cancelled)) goto done;
    const char *json = vr_db_result_value(result, 0U, 0U, NULL);
    if (json == NULL || (*response = strdup(json)) == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "workdir response allocation failed");
        goto done;
    }
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    free(root_text);
    free(scan.json);
    return okay;
}
