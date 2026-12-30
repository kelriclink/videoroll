#define _POSIX_C_SOURCE 200809L
#include "bili_auto_append.h"
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"
#include "videoroll/terminal_youdub.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unistd.h>

#define GATE "VIDEOROLL_C_ENABLE_BILI_AUTO_APPEND"
#define NATIVE "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI"

/* Run the same checks during discovery and again under the task and archive
 * locks. YouDub emits a native model id and nested install_task_asset receipt,
 * not an Echo review. Never use a cached review to qualify Index-Echo. */
enum field { TASK, FLOW, PUB, DUB, MODEL, KEY, SHA, BYTES, AID, RAW, SRT, TITLE, SHARED, ORIGINAL, FIELDS };
static const char candidates[] =
    "SELECT t.id,w.id,p.id,d.id,r.model_job_id,a.storage_key,a.sha256,a.size_bytes,j.aid,"
    " r.source_video_key,r.source_srt_key,"
    " CASE WHEN jsonb_typeof(p.result#>'{submitted_meta,title}')='string' THEN p.result#>>'{submitted_meta,title}' END,"
    " CASE WHEN jsonb_typeof(p.result->'shared_dub_title_prefix')='string' THEN p.result->>'shared_dub_title_prefix' END,"
    " CASE WHEN jsonb_typeof(p.result->'original_title_prefix')='string' THEN p.result->>'original_title_prefix' END"
    " FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
    " JOIN vr2_jobs d ON d.workflow_id=w.id AND d.task_id=t.id AND d.generation=w.generation"
    " JOIN vr2_dubbing_runs r ON r.job_id=d.id AND r.task_id=t.id AND r.workflow_id=w.id"
    " JOIN vr2_jobs p ON p.id::text=w.configuration->>'post_publish_p2' AND p.task_id=t.id"
    " JOIN publish_jobs j ON j.id=p.id AND j.task_id=t.id"
    " JOIN assets a ON a.task_id=t.id AND a.storage_key=r.output_video_key AND a.kind::text='video_dubbed'"
    " JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'"
    " WHERE t.runtime_owner='rust' AND t.status::text='published' AND w.state='succeeded'"
    " AND w.configuration->'post_publish_auto_append'='true'::jsonb"
    " AND (w.configuration->'parallel_echo' IS NULL OR w.configuration->'parallel_echo'='false'::jsonb)"
    " AND d.stage='dubbing' AND d.state='succeeded' AND r.model_status='succeeded'"
    " AND d.result->>'engine'='youdub' AND NOT (d.result ? 'skipped')"
    " AND (NOT (d.result ? 'quality_review') OR d.result#>>'{quality_review,status}'='passed')"
    " AND d.result->>'native_id'=r.model_job_id::text AND d.result->>'video_key'=a.storage_key"
    " AND d.result#>>'{result,storage_key}'=a.storage_key AND d.result#>>'{result,sha256}'=a.sha256"
    " AND jsonb_typeof(d.result#>'{result,size_bytes}')='number' AND d.result#>>'{result,size_bytes}'=a.size_bytes::text"
    " AND a.size_bytes BETWEEN 1 AND 17179869184 AND a.size_bytes=o.size_bytes AND a.sha256=o.checksum_sha256"
    " AND a.sha256 ~ '^[0-9a-f]{64}$' AND octet_length(a.storage_key)<=1024"
    " AND octet_length(r.source_video_key) BETWEEN 1 AND 1024 AND octet_length(r.source_srt_key) BETWEEN 1 AND 1024"
    " AND r.source_video_key=(SELECT storage_key FROM assets WHERE task_id=t.id AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1)"
    " AND r.source_srt_key=(SELECT storage_key FROM assets WHERE task_id=t.id AND kind::text='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1)"
    " AND p.stage='publish' AND p.state='succeeded' AND j.platform::text='bilibili' AND j.state::text='published'"
    " AND p.result->'native_bilibili'='true'::jsonb AND p.result->'confirmed'='true'::jsonb"
    " AND (p.result->'parts')::text='1' AND jsonb_typeof(p.result->'aid')='number'"
    " AND j.aid::text=p.result->>'aid' AND j.aid::text ~ '^[1-9][0-9]{0,18}$'"
    " AND j.bvid=p.result->>'bvid' AND left(j.bvid,2)='BV' AND octet_length(j.bvid)<=32"
    " AND octet_length(p.result::text)<=65536"
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends x WHERE x.publish_job_id=p.id OR x.aid::text=j.aid::text)";

typedef enum { HELD, QUEUED, FAILED, UNCONFIRMED } outcome;

static bool query(vr_db_transaction *tx, vr_db_result **result, const char *sql,
                  int n, const char *const args[], vr_error *error) {
    vr_db_result_free(*result);
    *result = NULL;
    return vr_db_transaction_query(tx, sql, n, args, result, error);
}

static bool select_proof(vr_db_transaction *tx, vr_db_result **result,
                         const char *const row[], vr_error *error) {
    char sql[sizeof(candidates) + 256];
    const char *suffix = row ?
        " AND t.id=$1::uuid AND w.id=$2::uuid AND p.id=$3::uuid AND d.id=$4::uuid"
        " FOR UPDATE OF p FOR SHARE OF w,d,r,j,a,o" :
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='publish.platforms' AND value_json->'bilibili'='true'::jsonb)"
        " ORDER BY d.updated_at,d.id LIMIT 20";
    int n = snprintf(sql, sizeof(sql), "%s%s", candidates, suffix);
    return n > 0 && (size_t)n < sizeof(sql) && query(tx, result, sql, row ? 4 : 0, row, error);
}

/* The published title is already bounded by the receipt budget. Keep Unicode
 * scalar boundaries, including the shared-prefix suffix reservation. */
static bool append_chars(char out[321], size_t *used, unsigned *left, const char *s,
                         size_t length, bool legacy, bool truncate) {
    for (int32_t pos = 0; pos < (int32_t)length;) {
        int32_t start = pos;
        UChar32 cp;
        U8_NEXT((const uint8_t *)s, pos, (int32_t)length, cp);
        if (cp < 0) return false;
        if (u_charType(cp) == U_CONTROL_CHAR) {
            if (legacy) continue;
            return false;
        }
        if (!*left) return truncate;
        memcpy(out + *used, s + start, (size_t)(pos - start));
        *used += (size_t)(pos - start);
        --*left;
    }
    return true;
}

static bool make_title(const char *const row[], char out[321]) {
    const char *text = row[TITLE] ? row[TITLE] : "已发布视频";
    const char *shared = row[SHARED], *old = "【熟肉】";
    size_t start, n, used = 0;
    if (strlen(text) > 1024 || (shared && strlen(shared) > 128) ||
        (row[ORIGINAL] && strlen(row[ORIGINAL]) > 128)) return false;
    if (!vr_management_trim_unicode_space(text, strlen(text), &start, &n)) return false;
    text += start;
    if (shared) {
        const char *prefixes[] = {shared, row[ORIGINAL] ? row[ORIGINAL] : old,
                                  "【熟肉/中配】", "【熟肉&中配】", old, "【中配】", NULL};
        for (;;) {
            size_t i = 0;
            while (prefixes[i] && (!*prefixes[i] || strlen(prefixes[i]) > n ||
                   memcmp(text, prefixes[i], strlen(prefixes[i])))) ++i;
            if (!prefixes[i]) break;
            size_t len = strlen(prefixes[i]);
            text += len;
            if (!vr_management_trim_unicode_space(text, n - len, &start, &n)) return false;
            text += start;
        }
        if (!n) { text = "视频"; n = strlen(text); }
    } else if (n >= strlen(old) && !memcmp(text, old, strlen(old))) {
        text += strlen(old);
        n -= strlen(old);
    }
    const char *prefix = shared ? shared : "【中配】";
    static const char suffix[] = "（中文配音）";
    size_t tail = sizeof(suffix) - 1;
    bool add = shared && (n < tail || memcmp(text + n - tail, suffix, tail));
    unsigned left = add ? 74U : 80U;
    if (!append_chars(out, &used, &left, prefix, strlen(prefix), false, false) ||
        !append_chars(out, &used, &left, text, n, !shared, true)) return false;
    if (add) { memcpy(out + used, suffix, tail); used += tail; }
    out[used] = 0;
    return used > 0;
}

static bool owned(const char *key, const char *dir, const char *task) {
    char prefix[64];
    int n = snprintf(prefix, sizeof(prefix), "%s/%s/", dir, task);
    return n > 0 && (size_t)n < sizeof(prefix) && !strncmp(key, prefix, (size_t)n) &&
           vr_storage_key_valid(key, strlen(key));
}

static bool identity(const char *const row[]) {
    vr_terminal_youdub_candidate id;
    char *fields[] = {id.task, id.flow, id.job, id.native};
    const char *values[] = {row[TASK], row[FLOW], row[DUB], row[MODEL]};
    for (size_t i = 0; i < 4; ++i) {
        if (!values[i] || strlen(values[i]) != 36) return false;
        memcpy(fields[i], values[i], 37);
    }
    char *end = NULL;
    errno = 0;
    long long aid = strtoll(row[AID], &end, 10);
    if (errno || *end || aid <= 0 || !vr_terminal_youdub_identity(&id)) return false;
    char base[96];
    int n = snprintf(base, sizeof(base), "v2/dubbing/%s/%s.", id.task, id.job);
    return n > 0 && (size_t)n < sizeof(base) && !strncmp(row[KEY], base, (size_t)n) &&
           (!strcmp(row[KEY] + n, "mp4") || !strcmp(row[KEY] + n, "mkv")) &&
           (owned(row[RAW], "v2/raw", id.task) || owned(row[RAW], "raw", id.task)) &&
           (owned(row[SRT], "v2/sub", id.task) || owned(row[SRT], "v2/subtitles", id.task) ||
            owned(row[SRT], "sub", id.task));
}

static bool within_budget(void *context, vr_error *error) {
    struct timespec now;
    (void)error;
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec < *(time_t *)context;
}

/* Hash before taking locks. Keep the descriptor pinned and re-open the exact
 * path without following symlinks after the last write, before COMMIT. */
static bool unchanged(const char *root, const char *key, const struct stat *initial, vr_error *error) {
    uint64_t size;
    struct stat st;
    int fd = vr_storage_open_file(root, key, &size, error);
    if (fd < 0) return false;
    bool ok = fstat(fd, &st) == 0 && st.st_dev == initial->st_dev && st.st_ino == initial->st_ino &&
              st.st_size == initial->st_size && st.st_ctim.tv_sec == initial->st_ctim.tv_sec &&
              st.st_ctim.tv_nsec == initial->st_ctim.tv_nsec;
    (void)close(fd);
    return ok;
}

static outcome admit(vr_db_pool *pool, const char *root, const char *const row[], vr_error *error) {
    char title[321], digest[65];
    if (!identity(row) || !make_title(row, title)) return HELD;
    uint64_t size, hashed;
    int fd = vr_storage_open_file(root, row[KEY], &size, error);
    if (fd < 0) return HELD;
    struct stat initial;
    struct timespec now;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL, *expected = NULL;
    outcome status = HELD;
    if (size != strtoull(row[BYTES], NULL, 10) || fstat(fd, &initial) || initial.st_nlink != 1 ||
        clock_gettime(CLOCK_MONOTONIC, &now)) goto done;
    time_t deadline = now.tv_sec + 120;
    if (!vr_storage_fd_sha256_controlled(fd, digest, &hashed, within_budget, &deadline, error) ||
        hashed != size || strcmp(digest, row[SHA])) goto done;

    status = FAILED;
    if (!vr_db_transaction_begin(pool, &tx, error) ||
        !query(tx, &r, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED", 0, NULL, error) ||
        !query(tx, &r, "SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
               " AND status::text='published' FOR UPDATE", 1, row, error)) goto done;
    if (!vr_db_result_rows(r)) goto held;
    /* Same lock key as manual/native/historical admission. The next statement
     * must see a competing commit even on a repeatable-read default session. */
    if (!query(tx, &r, "SELECT pg_advisory_xact_lock($1::bigint)", 1, &row[AID], error) ||
        !query(tx, &r, "SELECT 1 FROM app_settings WHERE key='publish.platforms'"
               " AND value_json->'bilibili'='true'::jsonb FOR SHARE", 0, NULL, error)) goto done;
    if (vr_db_result_rows(r) != 1) goto held;
    if (!query(tx, &r, "SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind::text IN ('video_raw','subtitle_srt')"
               " AND storage_key IN ($2,$3) FOR SHARE", 3, (const char *[]){row[TASK],row[RAW],row[SRT]}, error)) goto done;
    if (vr_db_result_rows(r) != 2) goto held;
    if (!select_proof(tx, &r, row, error)) goto done;
    if (vr_db_result_rows(r) != 1) goto held;
    for (size_t i = 0; i < FIELDS; ++i) {
        const char *v = vr_db_result_value(r, 0, i, NULL);
        if (v ? !row[i] || strcmp(v, row[i]) : row[i] != NULL) goto held;
    }
    const char *args[] = {row[PUB], row[TASK], row[DUB], row[AID], row[KEY], title};
    /* Do not resurrect partially populated evidence. Verify the whole original
     * operation after the pin, not just the fields returned by UPDATE. */
    if (!query(tx, &expected,
        "SELECT encode(sha256(convert_to((to_jsonb(i)||jsonb_build_object("
        " 'p2_dubbing_job_id',$3::uuid,'p2_aid',$4::bigint,'p2_output_video_key',$5::text,"
        " 'p2_title',$6::text,'p2_state','queued','p2_attempt',1,'p2_created_at',now(),'updated_at',now()))::text,'UTF8')),'hex')"
        " FROM operation_inbox i WHERE id=$1::uuid AND task_id=$2::uuid AND p2_state IS NULL"
        " AND p2_attempt IS NULL AND p2_aid IS NULL AND p2_dubbing_job_id IS NULL AND p2_title IS NULL"
        " AND p2_output_video_key IS NULL AND p2_uploaded_filename IS NULL AND p2_uploaded_cid IS NULL"
        " AND p2_last_error IS NULL AND p2_operator_evidence IS NULL AND p2_created_at IS NULL"
        " AND p2_claimed_at IS NULL AND p2_finished_at IS NULL"
        " AND NOT EXISTS(SELECT 1 FROM storage_object_refs WHERE owner_type='native_bilibili_p2' AND owner_id=i.id)",
        6, args, error)) goto done;
    if (vr_db_result_rows(expected) != 1) goto held;
    unsigned long count;
    if (!query(tx, &r,
        "UPDATE operation_inbox SET p2_dubbing_job_id=$3::uuid,p2_aid=$4::bigint,p2_output_video_key=$5,"
        " p2_title=$6,p2_state='queued',p2_attempt=1,p2_created_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND stage='publish' AND status='succeeded'"
        " AND runtime_engine='rust-v2' AND p2_state IS NULL", 6, args, error) ||
        !vr_db_result_affected_rows(r, &count) || count != 1 ||
        !query(tx, &r, "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
               " VALUES($1,'native_bilibili_p2',$2::uuid,'p2_video')", 2, (const char *[]){row[KEY],row[PUB]}, error) ||
        !vr_db_result_affected_rows(r, &count) || count != 1 ||
        !query(tx, &r, "SELECT 1 FROM operation_inbox i JOIN storage_object_refs f ON f.owner_id=i.id"
               " JOIN storage_objects o ON o.storage_key=f.storage_key WHERE i.id=$1::uuid"
               " AND f.owner_type='native_bilibili_p2' AND f.role='p2_video' AND f.storage_key=$2 AND o.state='live'"
               " AND encode(sha256(convert_to(to_jsonb(i)::text,'UTF8')),'hex')=$3 FOR SHARE OF f", 3,
               (const char *[]){row[PUB],row[KEY],vr_db_result_value(expected, 0, 0, NULL)}, error) ||
        vr_db_result_rows(r) != 1 || !unchanged(root, row[KEY], &initial, error)) goto done;
    status = vr_db_transaction_commit(tx, error) ? QUEUED : UNCONFIRMED;
    tx = NULL;
    goto done;
held:
    status = HELD;
done:
    if (tx && !vr_db_transaction_rollback_checked(tx)) status = UNCONFIRMED;
    vr_db_result_free(expected);
    vr_db_result_free(r);
    (void)close(fd);
    return status;
}

int vr_bili_auto_append_main(void) {
    vr_config config;
    vr_error error = {0};
    const char *gate = getenv(GATE), *native = getenv(NATIVE);
    if (!gate || strcmp(gate, "true") || !native || strcmp(native, "true")) {
        fprintf(stderr, "P2 auto append requires " GATE "=true and " NATIVE "=true\n");
        return 2;
    }
    if (!vr_config_load(&config, &error) || !config.native_bilibili_allowed ||
        !*config.database_url || !*config.storage_root) {
        fprintf(stderr, "Invalid P2 auto append configuration\n");
        return 2;
    }
    vr_db_pool *pool = NULL;
    vr_db_transaction *tx = NULL;
    vr_db_result *records = NULL;
    size_t queued = 0, held = 0, failed = 0;
    int rc = 1;
    if (!vr_db_pool_open(config.database_url, 1, 10, &pool, &error) ||
        !vr_db_query_params(pool, "SET statement_timeout='10s'", 0, NULL, &records, &error)) goto setup;
    vr_db_result_free(records);
    records = NULL;
    if (!vr_db_transaction_begin_read_only(pool, &tx, &error)) goto setup;
    if (!select_proof(tx, &records, NULL, &error)) {
        vr_db_transaction_rollback(tx);
        goto setup;
    }
    if (!vr_db_transaction_commit(tx, &error)) goto setup;
    for (size_t i = 0; i < vr_db_result_rows(records); ++i) {
        const char *row[FIELDS];
        for (size_t k = 0; k < FIELDS; ++k) row[k] = vr_db_result_value(records, i, k, NULL);
        switch (admit(pool, config.storage_root, row, &error)) {
            case QUEUED: ++queued; break;
            case HELD: ++held; break;
            case FAILED: ++failed; break;
            case UNCONFIRMED:
                fprintf(stderr, "P2 transaction unconfirmed; inspect durable state (confirmed queued=%zu)\n", queued);
                goto done;
        }
    }
    printf("P2 auto append: queued=%zu held=%zu failed=%zu\n", queued, held, failed);
    rc = failed ? 1 : 0;
    goto done;
setup:
    fprintf(stderr, "P2 auto append database setup or discovery failed\n");
done:
    vr_db_result_free(records);
    vr_db_pool_close(pool);
    return rc;
}
