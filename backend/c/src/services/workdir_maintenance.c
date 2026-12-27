#define _GNU_SOURCE
#include "videoroll/workdir_maintenance.h"
#include "videoroll/json.h"
#include <yyjson.h>
#include <linux/fs.h>
#include "videoroll/maintenance_cleanup_fixture.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <openssl/evp.h>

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
    EVP_MD_CTX *proof_digest; /* NULL on unchanged read-only report */
    uint64_t proof_mount;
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

static bool same_node(const struct stat *a,const struct stat *b) {
    return a->st_dev==b->st_dev && a->st_ino==b->st_ino &&
           a->st_mode==b->st_mode && a->st_size==b->st_size &&
           !later(a->st_mtim,b->st_mtim) && !later(b->st_mtim,a->st_mtim) &&
           !later(a->st_ctim,b->st_ctim) && !later(b->st_ctim,a->st_ctim);
}
/* Linux openat2 RESOLVE_NO_XDEV also rejects same-device bind mounts.
 * Refuse proof when kernel/statx mask is unsupported; no weaker fallback. */
static int proof_open_child(int parent,const char *name,int flags) {
    const struct open_how how={
        .flags=(uint64_t)(unsigned int)(flags|O_CLOEXEC|O_NOFOLLOW),
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_XDEV|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
}
static bool proof_mount_id(int fd,uint64_t *mount) {
    struct statx sx={0};
    if(statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&sx)!=0||
       (sx.stx_mask&STATX_MNT_ID)==0)return false;
    *mount=sx.stx_mnt_id;
    return true;
}
static bool proof_same_mount(int fd,uint64_t mount) {
    uint64_t actual=0;
    return proof_mount_id(fd,&actual)&&actual==mount;
}
static bool proof_child_stat(int parent,const char *name,uint64_t mount,struct stat *meta) {
    const int fd=proof_open_child(parent,name,O_PATH);
    if(fd<0)return false;
    bool okay=proof_same_mount(fd,mount)&&fstat(fd,meta)==0;
    close(fd);return okay;
}
static bool proof_hash_entry(scan_result *scan,unsigned depth,const char *name,const struct stat *meta) {
    if(!scan->proof_digest)return true;
    const size_t len=strlen(name);
    return EVP_DigestUpdate(scan->proof_digest,&depth,sizeof(depth))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&len,sizeof(len))==1 &&
           EVP_DigestUpdate(scan->proof_digest,name,len)==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_dev,sizeof(meta->st_dev))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_ino,sizeof(meta->st_ino))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_mode,sizeof(meta->st_mode))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_size,sizeof(meta->st_size))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_mtim.tv_sec,sizeof(meta->st_mtim.tv_sec))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_mtim.tv_nsec,sizeof(meta->st_mtim.tv_nsec))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_ctim.tv_sec,sizeof(meta->st_ctim.tv_sec))==1 &&
           EVP_DigestUpdate(scan->proof_digest,&meta->st_ctim.tv_nsec,sizeof(meta->st_ctim.tv_nsec))==1;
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
        if (scan->proof_digest ? !proof_child_stat(dirfd(directory),entry->d_name,scan->proof_mount,&meta) :
            fstatat(dirfd(directory), entry->d_name, &meta, AT_SYMLINK_NOFOLLOW) != 0) {
            okay = false;
            break;
        }
        if (!proof_hash_entry(scan,depth,entry->d_name,&meta)) { okay=false;break; }
        if (S_ISLNK(meta.st_mode)) continue;
        if (later(meta.st_mtim, *latest)) *latest = meta.st_mtim;
        if (S_ISREG(meta.st_mode)) {
            if (meta.st_size < 0) { okay = false; break; }
            const uint64_t bytes = (uint64_t)meta.st_size;
            *size = UINT64_MAX - *size < bytes ? UINT64_MAX : *size + bytes;
        } else if (S_ISDIR(meta.st_mode)) {
            const int child = scan->proof_digest ? proof_open_child(dirfd(directory),entry->d_name,O_RDONLY|O_DIRECTORY) :
                              openat(dirfd(directory), entry->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            if (child < 0) { okay = false; break; }
            struct stat held;
            if (fstat(child, &held) != 0 || (scan->proof_digest && (!same_node(&held,&meta)||!proof_same_mount(child,scan->proof_mount)))) { close(child); okay = false; break; }
            okay = scan_tree(scan, depth + 1U, child, &held, size, latest);
        }
    }
        /* Verify nested directory identity and stable contents metadata
         * before returning a proof fingerprint. Normal GET remains unchanged. */
    if(scan->proof_digest){
        struct stat after;
        okay=okay && fstat(dirfd(directory),&after)==0 && same_node(metadata,&after);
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

/* Rust cleanup_inner performs before-scan, only iterates reclaimable
 * before entries, then a fresh after-scan. When that iteration is empty
 * there is no filesystem effect, so no producer/delete authority is needed.
 * Never advertise a dry-run or skip a reclaimable candidate as success.
 * Use the same shared lease DB and release before any positive receipt. */
static bool count_reclaimable(const vr_json_document *doc,vr_json_value entry,size_t index,void *opaque){
    (void)index;
    uint64_t *actual=opaque;bool value=false;
    if(!vr_json_value_is_bool(doc,vr_json_object_get_value(doc,entry,"reclaimable"),&value))return false;
    if(value)++*actual;
    return true;
}
static bool report_no_candidates(const char *json,bool *empty,vr_error *error){
    vr_json_document *doc=NULL;
    if(!json||!empty||!vr_json_parse(json,strlen(json),WORKDIR_MAX_JSON,&doc,error))return false;
    vr_json_value root=vr_json_root_value(doc);
    vr_json_value entries=vr_json_object_get_value(doc,root,"entries");
    uint64_t count=0,reclaimable=0;
    bool ok=vr_json_value_is_array(doc,entries)&&
        vr_json_value_u64(doc,vr_json_object_get_value(doc,root,"scanned_dirs"),&count)&&
        vr_json_value_u64(doc,vr_json_object_get_value(doc,root,"reclaimable_dirs"),&reclaimable)&&
        count==vr_json_value_size(doc,entries)&&reclaimable<=count;
    uint64_t actual=0;
    ok=ok&&vr_json_array_visit(doc,entries,count_reclaimable,&actual)&&actual==reclaimable;
    if(ok)*empty=actual==0U;
    vr_json_document_free(doc);return ok;
}
int vr_workdir_cleanup_noop(vr_db_pool *database,const atomic_bool *cancelled,
                            char **response,vr_error *error){
    if(!response)return 500;
    *response=NULL;
    if(!database||!error)return 500;
    int code=500;const char *detail="internal server error";
    vr_workdir_cleanup_lease lease={0};
    char *before=NULL,*after=NULL;
    bool no_candidates=false;
    if(cancelled&&atomic_load(cancelled))goto done;
    code=vr_workdir_cleanup_acquire(database,&lease,&detail,error);
    if(code!=200)goto done;
    code=500;detail="internal server error";
    if(vr_workdir_maintenance_json(database,cancelled,&before,error)&&
       report_no_candidates(before,&no_candidates,error)){
        if(!no_candidates){
            code=501;detail="workdir deletion ownership not qualified";
        }else if(vr_workdir_maintenance_json(database,cancelled,&after,error)&&
                 !(cancelled&&atomic_load(cancelled))){
            code=200;detail=NULL;
        }
    }
    /* Rust release failure takes precedence over cleanup's result. An owner
     * replacement is also held rather than claiming a confirmed receipt. */
    vr_error release;vr_error_clear(&release);
    if(!vr_workdir_cleanup_release_checked(database,&lease,&release)){
        code=500;detail="internal server error";*error=release;
    }
    if(cancelled&&atomic_load(cancelled)){code=500;detail="internal server error";}
done:
    free(before);
    if(code==200){*response=after;return code;}
    free(after);
    vr_json_document *doc=NULL;size_t length=0U;
    if(!detail)detail="internal server error";
    if(!vr_json_parse("{}",2U,128U,&doc,error)||
       !vr_json_object_set_string(doc,"detail",detail,strlen(detail),error)||
       !vr_json_write(doc,response,&length,error))code=500;
    vr_json_document_free(doc);return code;
}

/* Proof is deliberately read-only. A positive result is merely a snapshot,
 * not a lock on worker scheduling or permission for subsequent deletion. */
struct vr_workdir_candidate {
    char *root, *owner;
    const char *kind;
    int root_fd, parent_fd, fd;
    struct stat root_stat, parent_stat, stat;
    uint64_t size;
    struct timespec latest;
    unsigned char digest[32];
    uint64_t mount;
    char lease_owner[96];
};

static bool same_inode(const struct stat *a, const struct stat *b) {
    return S_ISDIR(a->st_mode) && S_ISDIR(b->st_mode) &&
           a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}
static bool same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}
static bool same_fingerprint_stat(const struct stat *a,const struct stat *b) {
    return same_inode(a,b) && same_time(a->st_mtim,b->st_mtim) &&
           same_time(a->st_ctim,b->st_ctim);
}
static bool named_inode(int parent,const char *name,const struct stat *expected,uint64_t mount) {
    struct stat now;
    return proof_child_stat(parent,name,mount,&now) && same_inode(&now,expected);
}
/* Walk every absolute root component without following any symlink,
 * including trailing slash and nonfinal ancestors. */
static int proof_open_root(const char *root) {
    if(!root||root[0]!='/'||root[1]=='\0')return -1;
    char *copy=strdup(root+1);if(!copy)return -1;
    int base=open("/",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    char *cursor=copy;
    while(base>=0&&cursor!=NULL){
        char *component=cursor;cursor=strchr(cursor,'/');if(cursor)*cursor++='\0';
        if(!component[0]||!strcmp(component,".")||!strcmp(component,"..")){close(base);base=-1;break;}
        int next=openat(base,component,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        close(base);base=next;
    }
    free(copy);return base;
}
static bool candidate_named(const vr_workdir_candidate *c) {
    int root=proof_open_root(c->root);struct stat actual;
    bool root_matches=root>=0&&fstat(root,&actual)==0&&same_inode(&actual,&c->root_stat)&&proof_same_mount(root,c->mount);
    if(root>=0)close(root);
    return root_matches &&
           named_inode(c->root_fd,c->kind,&c->parent_stat,c->mount) &&
           named_inode(c->parent_fd,c->owner,&c->stat,c->mount);
}
static bool candidate_scan(const vr_workdir_candidate *c,scan_result *scan,
                           uint64_t *size,struct timespec *latest,unsigned char digest[32]) {
    struct stat before,after;
    /* Separate open file description: dup would share directory offsets. */
    int fd = proof_open_child(c->fd,".",O_RDONLY|O_DIRECTORY);
    if(fd<0)return false;
    if(fstat(fd,&before)!=0||!same_fingerprint_stat(&before,&c->stat)||!proof_same_mount(fd,c->mount)||
       !candidate_named(c)){close(fd);return false;}
    *size=0U;*latest=before.st_mtim;
    scan->proof_mount=c->mount;
    scan->proof_digest=EVP_MD_CTX_new();
    unsigned int digest_size=0U;bool okay=false;
    if(scan->proof_digest && EVP_DigestInit_ex(scan->proof_digest,EVP_sha256(),NULL)==1){
        okay=scan_tree(scan,1U,fd,&before,size,latest) &&
             fstat(c->fd,&after)==0 && same_fingerprint_stat(&after,&before) &&
             candidate_named(c) && scan_active(scan) &&
             EVP_DigestFinal_ex(scan->proof_digest,digest,&digest_size)==1 && digest_size==32U;
    }else close(fd);
    EVP_MD_CTX_free(scan->proof_digest);scan->proof_digest=NULL;
    return okay;
}
static bool begin_candidate_scan(scan_result *scan,const atomic_bool *cancelled) {
    scan->cancelled=cancelled;
    if(clock_gettime(CLOCK_MONOTONIC,&scan->deadline)!=0)return false;
    scan->deadline.tv_sec+=WORKDIR_SCAN_SECONDS;
    return scan_active(scan);
}
void vr_workdir_candidate_free(vr_workdir_candidate *c) {
    if(c==NULL)return;
    if(c->fd>=0)close(c->fd);
    if(c->parent_fd>=0)close(c->parent_fd);
    if(c->root_fd>=0)close(c->root_fd);
    free(c->root);free(c->owner);free(c);
}
static bool candidate_capture(const char *root,const char *relative,
                                  const atomic_bool *cancelled,
                                  vr_workdir_candidate **out,vr_error *error) {
    if(out==NULL)return false;
    *out=NULL;
    scan_result scan={0};
    if(root==NULL||relative==NULL||root[0]!='/'||strlen(root)>4095U||
       strlen(relative)>265U||!begin_candidate_scan(&scan,cancelled))goto denied;
    const char *slash=strchr(relative,'/');
    if(slash==NULL||slash[1]=='\0'||strchr(slash+1,'/')||strchr(slash+1,'\\')||
       !strcmp(slash+1,".")||!strcmp(slash+1,".."))goto denied;
    const char *kind=NULL;
    if(slash-relative==8&&!memcmp(relative,"subtitle",8))kind="subtitle";
    if(slash-relative==6&&!memcmp(relative,"render",6))kind="render";
    if(slash-relative==7&&!memcmp(relative,"youtube",7))kind="youtube";
    if(kind==NULL)goto denied;
    /* A lossy UTF8 name from the visibility scan cannot identify a raw
     * directory with certainty; reject replacement codepoints too. */
    char *valid=lossy_utf8(slash+1);
    bool usable=valid!=NULL&&!strcmp(valid,slash+1)&&!strstr(valid,"\xef\xbf\xbd");
    free(valid);
    if(!usable)goto denied;
    vr_workdir_candidate *c=calloc(1,sizeof(*c));
    if(c==NULL)goto denied;
    c->root_fd=c->parent_fd=c->fd=-1;
    c->root=strdup(root);c->owner=strdup(slash+1);c->kind=kind;
    if(!c->root||!c->owner)goto fail;
    c->root_fd=proof_open_root(c->root);
    if(c->root_fd<0||fstat(c->root_fd,&c->root_stat)!=0||!proof_mount_id(c->root_fd,&c->mount))goto fail;
    c->parent_fd=proof_open_child(c->root_fd,kind,O_RDONLY|O_DIRECTORY);
    if(c->parent_fd<0||fstat(c->parent_fd,&c->parent_stat)!=0||!proof_same_mount(c->parent_fd,c->mount))goto fail;
    c->fd=proof_open_child(c->parent_fd,c->owner,O_RDONLY|O_DIRECTORY);
    if(c->fd<0||fstat(c->fd,&c->stat)!=0||!proof_same_mount(c->fd,c->mount)||
       !candidate_scan(c,&scan,&c->size,&c->latest,c->digest))goto fail;
    *out=c;
    return true;
fail:
    vr_workdir_candidate_free(c);
denied:
    vr_error_set(error,VR_ERROR_CONFLICT,"workdir candidate missing, changed or unsafe; retained");
    return false;
}
static bool candidate_verify(vr_db_pool *database,vr_workdir_cleanup_lease *lease,
                                  const vr_workdir_candidate *c,const atomic_bool *cancelled,
                                  char **report,vr_error *error) {
    scan_result scan={0};
    vr_db_transaction *transaction=NULL;
    vr_db_result *result=NULL;
    vr_json_document *doc=NULL;
    uint64_t size=0U;
    struct timespec latest={0};
    bool okay=false,reclaimable=false;
    char grace[32];unsigned char digest[32];
    if(!database||!lease||!c||!memchr(lease->owner,0,sizeof(lease->owner))||strcmp(lease->owner,c->lease_owner)||!begin_candidate_scan(&scan,cancelled)||
       !vr_workdir_cleanup_renew(database,lease,error))goto done;
    if(!candidate_scan(c,&scan,&size,&latest,digest)||size!=c->size||!same_time(latest,c->latest)||memcmp(digest,c->digest,32U)||
       !append(&scan,"[",1U)||!record(&scan,c->kind,c->owner,size,latest)||!append(&scan,"]",1U))goto done;
    (void)snprintf(grace,sizeof(grace),"%lld",grace_seconds());
    const char *params[]={c->root,scan.json,grace};
    if(!scan_active(&scan)||!vr_db_transaction_begin(database,&transaction,error)||
       !vr_db_transaction_query(transaction,"SET LOCAL statement_timeout='1s'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(!vr_db_transaction_query(transaction,"SET LOCAL lock_timeout='250ms'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(!scan_active(&scan)||!vr_db_transaction_query(transaction,classify_sql,3,params,&result,error)||
       vr_db_result_rows(result)!=1U||vr_db_result_is_null(result,0U,0U))goto done;
    const char *response=vr_db_result_value(result,0U,0U,NULL);
    if(!response||!vr_json_parse(response,strlen(response),16384U,&doc,error))goto done;
    vr_json_value entries=vr_json_object_get_value(doc,vr_json_root_value(doc),"entries");
    if(!vr_json_value_is_array(doc,entries)||vr_json_value_size(doc,entries)!=1U)goto done;
    vr_json_value entry=vr_json_array_get_value(doc,entries,0U);
    vr_json_value flag=vr_json_object_get_value(doc,entry,"reclaimable");
    if(!vr_json_value_is_bool(doc,flag,&reclaimable)||!reclaimable)goto done;
    char *initial_report=report?strdup(response):NULL;
    if(report&&!initial_report)goto done;
    vr_db_result_free(result);result=NULL;
    vr_db_transaction_rollback(transaction);transaction=NULL;
    /* Repeat the same fd-based fingerprint after the DB snapshot, and
     * renew only if original ownership remains live. No unlink follows. */
    if(!candidate_scan(c,&scan,&size,&latest,digest)||size!=c->size||!same_time(latest,c->latest)||memcmp(digest,c->digest,32U)||
       !vr_workdir_cleanup_renew(database,lease,error)||!scan_active(&scan)||!candidate_named(c)){free(initial_report);goto done;}
    if(report)*report=initial_report;
    okay=true;
done:
    vr_json_document_free(doc);vr_db_result_free(result);
    if(transaction)vr_db_transaction_rollback(transaction);
    free(scan.json);
    if(!okay&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"workdir candidate changed, active or unsafe; retained");
    return okay;
}

/* Single-candidate initial report and exact stamp are created together; no
 * untrusted caller can present a path-only visibility entry as a stamp. */
bool vr_workdir_candidate_begin(vr_db_pool *database,vr_workdir_cleanup_lease *lease,
                                const char *root,const char *relative,const atomic_bool *cancelled,
                                vr_workdir_candidate **out,char **report,vr_error *error) {
    if(!out||!report)return false;
    *out=NULL;*report=NULL;
    if(!database||!lease||!lease->held||!lease->owner[0]||!memchr(lease->owner,0,sizeof(lease->owner))||
       (cancelled&&atomic_load(cancelled))||!vr_workdir_cleanup_renew(database,lease,error))return false;
    vr_workdir_candidate *c=NULL;
    if(!candidate_capture(root,relative,cancelled,&c,error))return false;
    memcpy(c->lease_owner,lease->owner,sizeof(c->lease_owner));
    if(!candidate_verify(database,lease,c,cancelled,report,error)){
        vr_workdir_candidate_free(c);return false;
    }
    *out=c;return true;
}
bool vr_workdir_candidate_recheck(vr_db_pool *database,vr_workdir_cleanup_lease *lease,
                                  const vr_workdir_candidate *c,const atomic_bool *cancelled,
                                  vr_error *error) {
    return candidate_verify(database,lease,c,cancelled,NULL,error);
}

bool vr_workdir_candidate_recheck_tx_draft(vr_db_pool *db,vr_cleanup_fixture_fs *fs,vr_db_transaction *tx,vr_workdir_cleanup_lease *lease,
    const vr_workdir_candidate *c,const atomic_bool *cancelled,vr_error *error){
#if !defined(VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR) || VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR != 1
    vr_error_set(error,VR_ERROR_CONFLICT,"workdir locked candidate not qualified");return false;
#else
    scan_result scan={0};vr_db_result *result=NULL;vr_json_document *doc=NULL;
    uint64_t size=0;struct timespec latest={0},now={0};unsigned char digest[32];char grace[32];bool okay=false,reclaimable=false;
    if(!tx||!lease||!lease->held||!c||!memchr(lease->owner,0,sizeof(lease->owner))||
       strcmp(lease->owner,c->lease_owner)||
       !vr_cleanup_fixture_workdir_candidate_root_draft(fs,db,tx,c->root,c->root_fd,error)||
       !vr_cleanup_fixture_fence_lease_draft(fs,tx,lease->owner,error)||!begin_candidate_scan(&scan,cancelled))goto done;
    const char *owner=lease->owner;
    if(!vr_db_transaction_query(tx,"SELECT value_json->>'lock_until' FROM app_settings WHERE key='orchestrator.workdir_maintenance'"
       " AND value_json->>'lock_owner'=$1 FOR UPDATE",1,&owner,&result,error)||vr_db_result_rows(result)!=1||clock_gettime(CLOCK_REALTIME,&now))goto done;
    size_t until_len=0;const char *until=vr_db_result_value(result,0,0,&until_len);
    if(!until||!vr_workdir_cleanup_lock_active(until,until_len,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec))goto done;
    vr_db_result_free(result);result=NULL;
    if(!candidate_scan(c,&scan,&size,&latest,digest)||size!=c->size||!same_time(latest,c->latest)||memcmp(digest,c->digest,32U)||
       !append(&scan,"[",1U)||!record(&scan,c->kind,c->owner,size,latest)||!append(&scan,"]",1U))goto done;
    snprintf(grace,sizeof(grace),"%lld",grace_seconds());const char *params[]={c->root,scan.json,grace};
    if(!scan_active(&scan)||!vr_db_transaction_query(tx,classify_sql,3,params,&result,error)||
       vr_db_result_rows(result)!=1||vr_db_result_is_null(result,0,0))goto done;
    const char *response=vr_db_result_value(result,0,0,NULL);
    if(!response||!vr_json_parse(response,strlen(response),16384U,&doc,error))goto done;
    vr_json_value entries=vr_json_object_get_value(doc,vr_json_root_value(doc),"entries");
    if(!vr_json_value_is_array(doc,entries)||vr_json_value_size(doc,entries)!=1U)goto done;
    vr_json_value entry=vr_json_array_get_value(doc,entries,0U),flag=vr_json_object_get_value(doc,entry,"reclaimable");
    if(!vr_json_value_is_bool(doc,flag,&reclaimable)||!reclaimable)goto done;
    vr_db_result_free(result);result=NULL;
    if(!candidate_scan(c,&scan,&size,&latest,digest)||size!=c->size||!same_time(latest,c->latest)||memcmp(digest,c->digest,32U)||
       !scan_active(&scan)||!candidate_named(c))goto done;
    okay=true;
done:vr_json_document_free(doc);vr_db_result_free(result);free(scan.json);
    if(!okay&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"workdir locked candidate changed or lease lost; retained");
    return okay;
#endif
}
#define WORKDIR_DRY_CAP 50U
#define WORKDIR_DRY_SECONDS 60

void vr_workdir_cleanup_dry_clear(vr_workdir_cleanup_dry_result *r) {
    if(r==NULL)return;
    free(r->before_json);free(r->after_json);memset(r,0,sizeof(*r));
}
static bool equal_entry_field(const vr_json_document *a,vr_json_value av,
                              vr_json_document *b,vr_json_value bv,const char *key) {
    const char *as,*bs;size_t an,bn;
    return vr_json_value_is_string(a,vr_json_object_get_value(a,av,key),&as,&an)&&
           vr_json_value_is_string(b,vr_json_object_get_value(b,bv,key),&bs,&bn)&&an==bn&&!memcmp(as,bs,an);
}
static bool matches_initial(const vr_json_document *before,vr_json_value entry,const char *initial) {
    vr_error error;vr_json_document *doc=NULL;
    if(!initial||!vr_json_parse(initial,strlen(initial),16384U,&doc,&error))return false;
    vr_json_value entries=vr_json_object_get_value(doc,vr_json_root_value(doc),"entries");
    bool same=false;uint64_t asize,bsize;
    if(vr_json_value_is_array(doc,entries)&&vr_json_value_size(doc,entries)==1U){
        vr_json_value current=vr_json_array_get_value(doc,entries,0U);
        same=equal_entry_field(before,entry,doc,current,"rel_path")&&
             equal_entry_field(before,entry,doc,current,"modified_at")&&
             vr_json_value_u64(before,vr_json_object_get_value(before,entry,"size_bytes"),&asize)&&
             vr_json_value_u64(doc,vr_json_object_get_value(doc,current,"size_bytes"),&bsize)&&asize==bsize;
    }
    vr_json_document_free(doc);return same;
}
typedef struct {
    vr_db_pool *database;
    vr_workdir_cleanup_lease *lease;
    scan_result *budget;
    const atomic_bool *cancelled;
    const char *root;
    vr_workdir_cleanup_dry_result *out;
} dry_visit_context;
static bool dry_visit(const vr_json_document *before,vr_json_value entry,size_t index,void *opaque) {
    (void)index;
    dry_visit_context *ctx=opaque;
    if(!scan_active(ctx->budget)||!ctx->lease->held)return false;
    bool reclaimable=false;
    if(!vr_json_value_is_bool(before,vr_json_object_get_value(before,entry,"reclaimable"),&reclaimable))return false;
    if(!reclaimable)return true;
    if(ctx->out->considered>=WORKDIR_DRY_CAP){ctx->out->limited++;return true;}
    ctx->out->considered++;
    const char *path=NULL;size_t length=0U;
    vr_workdir_candidate *candidate=NULL;char *initial=NULL;
    vr_error item;vr_error_clear(&item);
    bool verified=vr_json_value_is_string(before,vr_json_object_get_value(before,entry,"rel_path"),&path,&length)&&
        length<=265U&&!memchr(path,0,length)&&
        vr_workdir_candidate_begin(ctx->database,ctx->lease,ctx->root,path,ctx->cancelled,&candidate,&initial,&item)&&
        matches_initial(before,entry,initial)&&
        vr_workdir_candidate_recheck(ctx->database,ctx->lease,candidate,ctx->cancelled,&item);
    if(verified)ctx->out->verified++;else ctx->out->retained++;
    vr_workdir_candidate_free(candidate);free(initial);
    if(!ctx->lease->held||!scan_active(ctx->budget))return false;
    return true;
}
bool vr_workdir_cleanup_dry_run(vr_db_pool *database,const atomic_bool *cancelled,
                                vr_workdir_cleanup_dry_result *out,vr_error *error) {
    if(!out)return false;
    memset(out,0,sizeof(*out));
    if(!database)return false;
    scan_result budget={0};
    if(!begin_candidate_scan(&budget,cancelled))return false;
    budget.deadline.tv_sec+=WORKDIR_DRY_SECONDS-WORKDIR_SCAN_SECONDS;
    vr_workdir_cleanup_lease lease={0};
    const char *detail=NULL;
    if(vr_workdir_cleanup_acquire(database,&lease,&detail,error)!=200)return false;
    vr_json_document *before=NULL;
    bool okay=false;
    const char *root=getenv("VIDEOROLL_V2_WORK_DIR");
    if(root==NULL)root=getenv("WORK_DIR");
    if(root==NULL)root="/tmp/videoroll";
    if(!scan_active(&budget)||!vr_workdir_maintenance_json(database,cancelled,&out->before_json,error)||
       !vr_json_parse(out->before_json,strlen(out->before_json),WORKDIR_MAX_JSON,&before,error))goto done;
    vr_json_value entries=vr_json_object_get_value(before,vr_json_root_value(before),"entries");
    if(!vr_json_value_is_array(before,entries)||vr_json_value_size(before,entries)>WORKDIR_MAX_DIRS)goto done;
    dry_visit_context ctx={database,&lease,&budget,cancelled,root,out};
    if(!vr_json_array_visit(before,entries,dry_visit,&ctx))goto done;
    /* No disk effects; after-report may legitimately differ if scheduler
     * writes occurred. Never label verified candidates deleted. */
    if(!vr_workdir_cleanup_renew(database,&lease,error)||!scan_active(&budget)||
       !vr_workdir_maintenance_json(database,cancelled,&out->after_json,error)||
       !scan_active(&budget)||!vr_workdir_cleanup_renew(database,&lease,error))goto done;
    okay=true;
done:
    vr_json_document_free(before);
    vr_error release;vr_error_clear(&release);
    if(!vr_workdir_cleanup_release(database,&lease,&release)&&okay){
        *error=release;okay=false;
    }
    if(!okay){
        vr_workdir_cleanup_dry_clear(out);
        if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"workdir dry-run canceled or lease lost; retained");
    }
    return okay;
}


/* Keep the shared lease live even for a large tree. A lost lease stops
 * further unlink operations and leaves the stage available for recovery. */
typedef struct {
    vr_db_pool *db;
    vr_workdir_cleanup_lease *lease;
    const atomic_bool *cancel;
    int64_t renew_at;
} removal_context;

static bool removal_active(removal_context *ctx) {
    if((ctx->cancel&&atomic_load(ctx->cancel))||!ctx->lease->held)return false;
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now))return false;
    int64_t current=(int64_t)now.tv_sec*1000+now.tv_nsec/1000000;
    if(current>=ctx->renew_at){
        vr_error error;vr_error_clear(&error);
        if(!vr_workdir_cleanup_renew(ctx->db,ctx->lease,&error))return false;
        ctx->renew_at=current+ctx->lease->ttl_seconds*1000/3;
    }
    return true;
}

/* Rename into a private sibling before recursive removal. Directory
 * descriptors prevent following symlinks or crossing mounted filesystems. */
static bool removal_tree(int fd,uint64_t mount,removal_context *ctx,
                         unsigned depth,size_t *visited) {
    if(depth>WORKDIR_MAX_DEPTH||!removal_active(ctx))return false;
    int copy=proof_open_child(fd,".",O_RDONLY|O_DIRECTORY);
    if(copy<0)return false;
    DIR *dir=fdopendir(copy);
    if(!dir){close(copy);return false;}
    bool ok=true;
    for(;;){
        errno=0;
        struct dirent *entry=readdir(dir);
        if(!entry){if(errno)ok=false;break;}
        if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
        if(++*visited>WORKDIR_MAX_ENTRIES||!removal_active(ctx)){ok=false;break;}
        struct stat before,current;
        int item=proof_open_child(dirfd(dir),entry->d_name,O_PATH);
        if(item<0||fstat(item,&before)||!proof_same_mount(item,mount)){
            if(item>=0)close(item);
            ok=false;break;
        }
        if(S_ISDIR(before.st_mode)){
            int child=proof_open_child(dirfd(dir),entry->d_name,O_RDONLY|O_DIRECTORY);
            struct stat opened;
            if(child<0||fstat(child,&opened)||!same_inode(&opened,&before)||
               !proof_same_mount(child,mount)||!removal_tree(child,mount,ctx,depth+1U,visited)){
                if(child>=0)close(child);
                close(item);ok=false;break;
            }
            close(child);
        }
        if(fstatat(dirfd(dir),entry->d_name,&current,AT_SYMLINK_NOFOLLOW)||
           current.st_dev!=before.st_dev||current.st_ino!=before.st_ino||
           (current.st_mode&S_IFMT)!=(before.st_mode&S_IFMT)||!removal_active(ctx)||
           unlinkat(dirfd(dir),entry->d_name,S_ISDIR(before.st_mode)?AT_REMOVEDIR:0)){
            close(item);ok=false;break;
        }
        close(item);
    }
    closedir(dir);
    return ok;
}

static bool move_noreplace(int src,const char *name,int dst,const char *target){
    return syscall(SYS_renameat2,src,name,dst,target,RENAME_NOREPLACE)==0;
}

/* A failed removal is restored to its original name when possible.
 * Otherwise the private quarantine remains outside the scanned work trees. */
typedef enum {
    REMOVE_DONE,
    REMOVE_RETAINED,
    REMOVE_INCOMPLETE,
    REMOVE_QUARANTINED
} workdir_removal;

/* The stage name is an internal lease identifier. The origin file is
 * written before the rename so an interrupted cleanup can be reconciled. */
static bool stage_origin(int stage,const vr_workdir_candidate *c){
    int fd=openat(stage,"origin",O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return false;
    char path[267];
    int count=snprintf(path,sizeof(path),"%s/%s",c->kind,c->owner);
    bool ok=count>0&&(size_t)count<sizeof(path);
    size_t offset=0,length=ok?(size_t)count:0U;
    while(ok&&offset<length){
        ssize_t n=write(fd,path+offset,length-offset);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){ok=false;break;}
        offset+=(size_t)n;
    }
    if(ok&&fsync(fd))ok=false;
    if(close(fd))ok=false;
    return ok;
}

static workdir_removal remove_candidate(vr_workdir_candidate *c,removal_context *ctx,unsigned index) {
    if(!candidate_named(c)||!removal_active(ctx))return REMOVE_RETAINED;
    if(mkdirat(c->root_fd,".videoroll-cleanup",0700)&&errno!=EEXIST)return REMOVE_RETAINED;
    int quarantine=proof_open_child(c->root_fd,".videoroll-cleanup",O_RDONLY|O_DIRECTORY);
    if(quarantine<0||!proof_same_mount(quarantine,c->mount)){
        if(quarantine>=0)close(quarantine);
        return REMOVE_RETAINED;
    }
    char name[128];
    int n=snprintf(name,sizeof(name),"%s-%u",ctx->lease->owner,index);
    int stage=-1;
    bool created=false,moved=false,exact=false,removed=false,restored=false;
    if(n<0||(size_t)n>=sizeof(name)||strchr(name,'/')||mkdirat(quarantine,name,0700))goto done;
    created=true;
    stage=proof_open_child(quarantine,name,O_RDONLY|O_DIRECTORY);
    if(stage<0||!proof_same_mount(stage,c->mount)||!stage_origin(stage,c))goto done;
    /* Persist the mapping before the move. Filesystems that do not support
     * directory fsync can still return the original Rust-style error. */
    if(fsync(stage)||fsync(quarantine)||!removal_active(ctx))goto done;
    if(!move_noreplace(c->parent_fd,c->owner,stage,"content"))goto done;
    moved=true;
    (void)fsync(c->parent_fd);(void)fsync(stage);
    exact=named_inode(stage,"content",&c->stat,c->mount);
    size_t visited=0;
    removed=exact&&removal_tree(c->fd,c->mount,ctx,0,&visited)&&
        removal_active(ctx)&&named_inode(stage,"content",&c->stat,c->mount)&&
        unlinkat(stage,"content",AT_REMOVEDIR)==0;
    if(!removed&&ctx->lease->held){
        /* Revalidate ownership even on disconnect before restoring. */
        vr_error ignored;vr_error_clear(&ignored);
        if(vr_workdir_cleanup_renew(ctx->db,ctx->lease,&ignored))
            restored=move_noreplace(stage,"content",c->parent_fd,c->owner);
    }
    (void)fsync(c->parent_fd);(void)fsync(stage);
done:
    if(stage>=0){
        if(!moved||removed||restored){
            (void)unlinkat(stage,"origin",0);
            (void)unlinkat(quarantine,name,AT_REMOVEDIR);
        }
        close(stage);
    }else if(created)(void)unlinkat(quarantine,name,AT_REMOVEDIR);
    struct stat held,named;
    if(fstat(quarantine,&held)==0&&fstatat(c->root_fd,".videoroll-cleanup",&named,AT_SYMLINK_NOFOLLOW)==0&&
       same_inode(&held,&named))(void)unlinkat(c->root_fd,".videoroll-cleanup",AT_REMOVEDIR);
    close(quarantine);
    if(removed)return REMOVE_DONE;
    if(moved&&!restored)return REMOVE_QUARANTINED;
    if(moved&&exact)return REMOVE_INCOMPLETE;
    return REMOVE_RETAINED;
}

static bool append_cleanup_error(yyjson_mut_doc *d,yyjson_mut_val *errors,
                                 const char *path,const char *message) {
    size_t length=strlen(path)+strlen(message)+3U;
    char *text=malloc(length);
    if(!text)return false;
    snprintf(text,length,"%s: %s",path,message);
    yyjson_mut_val *value=yyjson_mut_strcpy(d,text);
    free(text);
    return value&&yyjson_mut_arr_append(errors,value);
}

/* A previous process may have stopped after the atomic move. Restore the
 * recorded path first and let the ordinary fresh classification decide
 * whether it is still eligible for deletion. Never replace a new path. */
static bool recovery_origin(int stage,char path[267]){
    int fd=proof_open_child(stage,"origin",O_RDONLY);
    if(fd<0)return false;
    struct stat st;
    bool ok=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_size>0&&st.st_size<=265;
    size_t n=0;
    while(ok&&n<(size_t)st.st_size){
        ssize_t got=read(fd,path+n,(size_t)st.st_size-n);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){ok=false;break;}
        n+=(size_t)got;
    }
    close(fd);
    if(!ok||memchr(path,0,n))return false;
    path[n]=0;
    char *slash=strchr(path,'/');
    if(!slash||!slash[1]||strchr(slash+1,'/')||strchr(slash+1,'\\')||
       !strcmp(slash+1,".")||!strcmp(slash+1,".."))return false;
    size_t kind=(size_t)(slash-path);
    return (kind==8U&&!memcmp(path,"subtitle",8U))||(kind==6U&&!memcmp(path,"render",6U))||
           (kind==7U&&!memcmp(path,"youtube",7U));
}
static bool recovery_warning(yyjson_mut_doc *out,yyjson_mut_val *errors,
                             const char *name,const char *why){
    char label[280];
    int n=snprintf(label,sizeof(label),".videoroll-cleanup/%s",name);
    return n>0&&(size_t)n<sizeof(label)&&append_cleanup_error(out,errors,label,why);
}
static bool recover_stages(const char *root,removal_context *ctx,
                           yyjson_mut_doc *out,yyjson_mut_val *errors){
    if(!root)return true;
    int root_fd=proof_open_root(root);
    if(root_fd<0)return false;
    uint64_t mount=0;
    int quarantine=-1,iterfd=-1;
    DIR *dir=NULL;bool ok=false;
    if(!proof_mount_id(root_fd,&mount))goto done;
    quarantine=proof_open_child(root_fd,".videoroll-cleanup",O_RDONLY|O_DIRECTORY);
    if(quarantine<0){ok=errno==ENOENT;goto done;}
    if(!proof_same_mount(quarantine,mount)||
       (iterfd=proof_open_child(quarantine,".",O_RDONLY|O_DIRECTORY))<0||
       !(dir=fdopendir(iterfd)))goto done;
    iterfd=-1;
    size_t count=0;
    for(;;){
        errno=0;struct dirent *ent=readdir(dir);
        if(!ent){ok=errno==0;break;}
        if(!strcmp(ent->d_name,".")||!strcmp(ent->d_name,".."))continue;
        if(++count>WORKDIR_MAX_DIRS||!removal_active(ctx))goto done;
        int stage=proof_open_child(quarantine,ent->d_name,O_RDONLY|O_DIRECTORY);
        char path[267];struct stat content;
        if(stage<0||!proof_same_mount(stage,mount)||!recovery_origin(stage,path)||
           !proof_child_stat(stage,"content",mount,&content)||!S_ISDIR(content.st_mode)){
            if(stage>=0)close(stage);
            if(!recovery_warning(out,errors,ent->d_name,"stage needs manual inspection"))goto done;
            continue;
        }
        char *slash=strchr(path,'/');*slash=0;
        int parent=proof_open_child(root_fd,path,O_RDONLY|O_DIRECTORY);
        bool restored=parent>=0&&proof_same_mount(parent,mount)&&removal_active(ctx)&&
            move_noreplace(stage,"content",parent,slash+1)&&
            named_inode(parent,slash+1,&content,mount);
        if(restored){
            (void)fsync(parent);(void)fsync(stage);
            (void)unlinkat(stage,"origin",0);
            (void)unlinkat(quarantine,ent->d_name,AT_REMOVEDIR);
        }else if(!recovery_warning(out,errors,ent->d_name,"could not restore original path")){
            if(parent>=0)close(parent);
            close(stage);goto done;
        }
        if(parent>=0)close(parent);
        close(stage);
    }
done:
    if(dir)closedir(dir);
    if(iterfd>=0)close(iterfd);
    if(quarantine>=0){
        struct stat held,named;
        if(fstat(quarantine,&held)==0&&fstatat(root_fd,".videoroll-cleanup",&named,AT_SYMLINK_NOFOLLOW)==0&&
           same_inode(&held,&named))(void)unlinkat(root_fd,".videoroll-cleanup",AT_REMOVEDIR);
        close(quarantine);
    }
    close(root_fd);
    return ok;
}

int vr_workdir_cleanup(vr_db_pool *db,const atomic_bool *cancelled,
                       char **response,const char **detail,vr_error *error) {
    if(!db||!response||!detail||!error)return 500;
    *response=NULL;
    *detail="internal server error";
    vr_workdir_cleanup_lease lease={0};
    int code=vr_workdir_cleanup_acquire(db,&lease,detail,error);
    if(code!=200)return code;

    char *before_text=NULL,*after_text=NULL,*resolved=NULL;
    vr_json_document *before=NULL;
    yyjson_doc *after=NULL;
    yyjson_mut_doc *out=NULL;
    yyjson_mut_val *paths=NULL,*errors=NULL,*root=NULL;
    uint64_t deleted_bytes=0;
    size_t deleted=0;
    bool ok=false;
    const char *configured=getenv("VIDEOROLL_V2_WORK_DIR");
    if(!configured)configured=getenv("WORK_DIR");
    if(!configured)configured="/tmp/videoroll";
    out=yyjson_mut_doc_new(NULL);
    if(!out||!(paths=yyjson_mut_arr(out))||!(errors=yyjson_mut_arr(out)))goto done;
    removal_context removal={.db=db,.lease=&lease,.cancel=cancelled};
    resolved=realpath(configured,NULL);
    if(!recover_stages(resolved,&removal,out,errors)||
       !vr_workdir_maintenance_json(db,cancelled,&before_text,error)||
       !vr_json_parse(before_text,strlen(before_text),WORKDIR_MAX_JSON,&before,error))goto done;
    vr_json_value entries=vr_json_object_get_value(before,vr_json_root_value(before),"entries");
    if(!vr_json_value_is_array(before,entries)||vr_json_value_size(before,entries)>WORKDIR_MAX_DIRS)goto done;
    size_t count=vr_json_value_size(before,entries);
    for(size_t i=0;i<count;i++){
        if((cancelled&&atomic_load(cancelled))||!lease.held)goto done;
        vr_json_value entry=vr_json_array_get_value(before,entries,i);
        bool reclaimable=false;
        if(!vr_json_value_is_bool(before,vr_json_object_get_value(before,entry,"reclaimable"),&reclaimable))goto done;
        if(!reclaimable)continue;
        if(deleted>=50U){
            if(!yyjson_mut_arr_append(errors,yyjson_mut_str(out,"cleanup batch limited to 50 directories; retry for remaining paths")))goto done;
            break;
        }
        const char *path=NULL;size_t path_len=0;uint64_t size=0;
        if(!vr_json_value_is_string(before,vr_json_object_get_value(before,entry,"rel_path"),&path,&path_len)||
           !path_len||path_len>265U||memchr(path,0,path_len)||
           !vr_json_value_u64(before,vr_json_object_get_value(before,entry,"size_bytes"),&size))goto done;
        char *name=strndup(path,path_len);
        if(!name)goto done;
        vr_workdir_candidate *candidate=NULL;
        char *initial=NULL;
        vr_error item;vr_error_clear(&item);
        bool verified=resolved&&vr_workdir_candidate_begin(db,&lease,resolved,name,cancelled,&candidate,&initial,&item)&&
            matches_initial(before,entry,initial)&&vr_workdir_candidate_recheck(db,&lease,candidate,cancelled,&item);
        workdir_removal result=verified?remove_candidate(candidate,&removal,(unsigned)i):REMOVE_RETAINED;
        vr_workdir_candidate_free(candidate);
        free(initial);
        if(result==REMOVE_DONE){
            deleted++;
            deleted_bytes=UINT64_MAX-deleted_bytes<size?UINT64_MAX:deleted_bytes+size;
            if(!yyjson_mut_arr_append(paths,yyjson_mut_strcpy(out,name))){free(name);goto done;}
        }else if(!append_cleanup_error(out,errors,name,
                    result==REMOVE_QUARANTINED?"cleanup incomplete; inspect .videoroll-cleanup":
                    result==REMOVE_INCOMPLETE?"cleanup incomplete; some files may have been removed":
                    verified?"directory replaced or unsafe; retained":"changed during cleanup; retained")){
            free(name);goto done;
        }
        free(name);
        if(!lease.held||(cancelled&&atomic_load(cancelled)))goto done;
    }
    if(!vr_workdir_cleanup_renew(db,&lease,error)||
       !vr_workdir_maintenance_json(db,cancelled,&after_text,error)||
       !(after=yyjson_read(after_text,strlen(after_text),0))||
       !yyjson_is_obj(yyjson_doc_get_root(after))||
       !(root=yyjson_val_mut_copy(out,yyjson_doc_get_root(after)))||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_dirs"),yyjson_mut_uint(out,deleted))||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_bytes"),yyjson_mut_uint(out,deleted_bytes))||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"deleted_paths"),paths)||
       !yyjson_mut_obj_put(root,yyjson_mut_str(out,"errors"),errors))goto done;
    yyjson_mut_doc_set_root(out,root);
    *response=yyjson_mut_write(out,0,NULL);
    if(!*response)goto done;
    ok=true;
done:
    yyjson_mut_doc_free(out);
    yyjson_doc_free(after);
    vr_json_document_free(before);
    free(before_text);free(after_text);free(resolved);
    vr_error release;vr_error_clear(&release);
    if(!vr_workdir_cleanup_release(db,&lease,&release)){
        if(ok)*error=release;
        ok=false;
    }
    if(!ok){
        free(*response);*response=NULL;
        *detail=(cancelled&&atomic_load(cancelled))?"workdir cleanup interrupted":"internal server error";
        return 500;
    }
    *detail=NULL;
    return 200;
}
