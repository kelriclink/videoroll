#define _POSIX_C_SOURCE 200809L

#include "videoroll/download_reuse.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "videoroll/youtube_sources.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MANUAL_DOWNLOAD_FILTER \
    "j.task_id=$1::uuid AND w.id=$2::uuid AND w.task_id=j.task_id " \
    "AND j.stage='download' AND j.state='pending' AND j.available_at<=now() " \
    "AND j.attempts<j.max_attempts AND w.current_stage='download' " \
    "AND w.state='running' AND w.generation=j.generation " \
    "AND w.configuration->'manual_download_only'='true'::jsonb " \
    "AND NOT (w.configuration ? 'source_recovery') " \
    "AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status " \
    "AND t.source_type IN ('local','youtube')"

static bool uuid_text(const char *value) {
    if (strlen(value) != 36U) return false;
    for (size_t index = 0; index < 36U; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (value[index] != '-') return false;
        } else if (strchr("0123456789abcdefABCDEF", value[index]) == NULL) {
            return false;
        }
    }
    return true;
}

static bool task_raw_key(const char *key, const char *task_id) {
    const char *identifier;
    if (!vr_storage_key_valid(key, strlen(key))) return false;
    if (strncmp(key, "v2/raw/", 7U) == 0) identifier = key + 7U;
    else if (strncmp(key, "raw/", 4U) == 0) identifier = key + 4U;
    else return false;
    return strlen(identifier) > 37U && strncasecmp(identifier, task_id, 36U) == 0 &&
           identifier[36] == '/';
}

/* The probe opens the same regular file descriptor instead of resolving the key again. */
bool vr_download_probe_duration(const char *binary, int file,
                                int64_t *milliseconds, vr_error *error) {
    int output[2];
    if (pipe(output) != 0) goto unavailable;

    pid_t child = fork();
    if (child == 0) {
        close(output[0]);
        int sink = open("/dev/null", O_WRONLY);
        if (sink < 0 || dup2(file, STDIN_FILENO) < 0 ||
            dup2(output[1], STDOUT_FILENO) < 0 || dup2(sink, STDERR_FILENO) < 0)
            _exit(127);
        close(output[1]);
        close(sink);
        signal(SIGALRM, SIG_DFL);
        alarm(30U);
        execlp(binary, binary, "-v", "error", "-protocol_whitelist", "file",
               "-format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm",
               "-show_entries", "format=duration:stream=codec_type",
               "-of", "json", "/proc/self/fd/0", (char *)NULL);
        _exit(127);
    }
    close(output[1]);
    if (child < 0) {
        close(output[0]);
        goto unavailable;
    }

    char buffer[16384];
    size_t length = 0;
    bool complete = false;
    while (length < sizeof(buffer)) {
        ssize_t count = read(output[0], buffer + length, sizeof(buffer) - length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            complete = count == 0;
            break;
        }
        length += (size_t)count;
    }
    close(output[0]);
    if (!complete) (void)kill(child, SIGKILL);
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (!complete || waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        goto unavailable;

    vr_json_document *document = NULL;
    if (!vr_json_parse(buffer, length, sizeof(buffer), &document, error)) goto unavailable;
    vr_json_value root = vr_json_root_value(document);
    vr_json_value format = vr_json_object_get_value(document, root, "format");
    vr_json_value duration = vr_json_object_get_value(document, format, "duration");
    vr_json_value streams = vr_json_object_get_value(document, root, "streams");
    const char *duration_text;
    size_t duration_length;
    bool video = false;
    for (size_t index = 0; index < vr_json_value_size(document, streams); ++index) {
        vr_json_value stream = vr_json_array_get_value(document, streams, index);
        vr_json_value codec_type = vr_json_object_get_value(document, stream, "codec_type");
        const char *type;
        size_t type_length;
        if (vr_json_value_is_string(document, codec_type, &type, &type_length) &&
            type_length == 5U && memcmp(type, "video", 5U) == 0) {
            video = true;
            break;
        }
    }
    bool valid = false;
    if (video && vr_json_value_is_string(document, duration, &duration_text, &duration_length)) {
        char *end;
        double seconds = strtod(duration_text, &end);
        double rounded = round(seconds * 1000.0);
        if (end == duration_text + duration_length && isfinite(rounded) &&
            seconds >= 0.1 && rounded < (double)INT64_MAX) {
            *milliseconds = (int64_t)rounded;
            valid = true;
        }
    }
    vr_json_document_free(document);
    if (valid) return true;

unavailable:
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "ffprobe did not return valid video duration");
    return false;
}

static bool changed_one(vr_db_transaction *transaction, const char *sql,
                        int count, const char *const args[], vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, count, args, &result, error))
        return false;
    unsigned long changed;
    bool okay = vr_db_result_affected_rows(result, &changed) && changed == 1UL;
    vr_db_result_free(result);
    if (!okay) vr_error_set(error, VR_ERROR_CONFLICT, "manual download evidence changed");
    return okay;
}

static bool lock_row(vr_db_transaction *transaction, const char *sql,
                     int count, const char *const args[], vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, count, args, &result, error))
        return false;
    bool found = vr_db_result_rows(result) == 1U;
    vr_db_result_free(result);
    if (!found) vr_error_set(error, VR_ERROR_CONFLICT, "manual download is no longer eligible");
    return found;
}

bool vr_download_reuse(vr_db_pool *database, const vr_config *config,
                       const char *task_id, const char *workflow_id,
                       bool *settled, vr_error *error) {
    static const char select_asset[] =
        "SELECT a.id::text,a.storage_key,a.sha256,a.size_bytes::text,t.source_type::text,"
        "t.source_url,j.id::text FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "JOIN tasks t ON t.id=j.task_id JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes "
        "FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind "
        "ORDER BY created_at DESC,id DESC LIMIT 1) a ON true WHERE " MANUAL_DOWNLOAD_FILTER;
    const char *args[] = {task_id, workflow_id};
    enum { ASSET_ID, STORAGE_KEY, SHA256, SIZE, SOURCE_TYPE, SOURCE_URL, JOB_ID, FIELD_COUNT };
    char *fields[FIELD_COUNT] = {0};
    vr_db_result *asset = NULL;
    vr_db_transaction *transaction = NULL;
    bool okay = false;
    int descriptor = -1;
    *settled = false;

    if (!uuid_text(task_id) || !uuid_text(workflow_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "task and workflow must be UUIDs");
        return false;
    }
    if (!vr_db_query_params(database, select_asset, 2, args, &asset, error)) goto done;
    if (vr_db_result_rows(asset) == 0U) {
        okay = true;
        goto done;
    }
    for (size_t index = 0U; index < FIELD_COUNT; ++index) {
        const char *value = vr_db_result_value(asset, 0, index, NULL);
        if (value == NULL) continue;
        fields[index] = strdup(value);
        if (fields[index] == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy download evidence");
            goto done;
        }
    }
    vr_db_result_free(asset);
    asset = NULL;
    const char *asset_id = fields[ASSET_ID];
    const char *key = fields[STORAGE_KEY];
    const char *expected_hash = fields[SHA256];
    const char *expected_size = fields[SIZE];
    const char *source_type = fields[SOURCE_TYPE];
    const char *source_url = fields[SOURCE_URL];
    const char *job_id = fields[JOB_ID];
    if (key == NULL || !task_raw_key(key, task_id)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered raw asset is outside the task raw directory");
        goto done;
    }
    char video_id[12];
    if (strcmp(source_type, "youtube") == 0 &&
        (source_url == NULL || !vr_youtube_video_id_from_url(source_url, video_id, error))) {
        if (source_url == NULL) vr_error_set(error, VR_ERROR_CONFLICT, "missing YouTube source");
        goto done;
    }
    uint64_t size, opened_size;
    struct stat before, after;
    int64_t milliseconds;
    char hash[65], size_text[32], duration_text[32];
    descriptor = vr_storage_open_file(config->storage_root, key, &opened_size, error);
    if (descriptor < 0) goto done;
    if (fstat(descriptor, &before) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to inspect registered source");
        goto done;
    }
    if (!vr_storage_fd_sha256(descriptor, hash, &size, error)) goto done;
    (void)snprintf(size_text, sizeof(size_text), "%" PRIu64, size);
    if (size == 0U || size != opened_size ||
        (expected_hash != NULL && strcasecmp(expected_hash, hash) != 0) ||
        (expected_size != NULL && strcmp(expected_size, size_text) != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered source checksum or size mismatch");
        goto done;
    }
    if (!vr_download_probe_duration(config->ffprobe_binary, descriptor,
                                    &milliseconds, error)) goto done;
    (void)snprintf(duration_text, sizeof(duration_text), "%" PRId64, milliseconds);

    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!lock_row(transaction,
                  "SELECT 1 WHERE pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
                  0, NULL, error) ||
        !lock_row(transaction, "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE", 1,
                  args, error) ||
        !lock_row(transaction, "SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE", 1,
                  (const char *const[]){workflow_id}, error) ||
        !lock_row(transaction, "SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE", 1,
                  (const char *const[]){job_id}, error)) goto done;

    /* This path only verifies an existing file. Claim and completion can therefore
     * be committed together, with no media work or waiting under database locks. */
    if (!lock_row(transaction,
        "SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "JOIN tasks t ON t.id=j.task_id WHERE " MANUAL_DOWNLOAD_FILTER
        " AND j.id=$3::uuid AND t.source_type::text=$4 AND t.source_url IS NOT DISTINCT FROM $5::text"
        " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause'"
        " AND value_json->'paused'='true'::jsonb)",
        5, (const char *const[]){task_id, workflow_id, job_id, source_type, source_url}, error))
        goto done;

    int current = vr_storage_open_file(config->storage_root, key, &opened_size, error);
    if (current < 0) goto done;
    bool same_file = fstat(current, &after) == 0 &&
        before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
        opened_size == size && before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
        before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    close(current);
    if (!same_file) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered source changed during verification");
        goto done;
    }

    if (!changed_one(transaction,
        "UPDATE assets SET duration_ms=$4::bigint WHERE id=$1::uuid AND storage_key=$2 "
        "AND task_id=$3::uuid AND kind='video_raw'::asset_kind "
        "AND sha256 IS NOT DISTINCT FROM $5::text AND size_bytes IS NOT DISTINCT FROM $6::bigint "
        "AND id=(SELECT id FROM assets WHERE task_id=$3::uuid AND kind='video_raw'::asset_kind "
        "ORDER BY created_at DESC,id DESC LIMIT 1)",
        6, (const char *const[]){asset_id, key, task_id, duration_text, expected_hash, expected_size}, error))
        goto done;
    if (strncmp(key, "v2/", 3U) == 0 &&
        (!changed_one(transaction,
            "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
            "VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') "
            "ON CONFLICT(storage_key) DO UPDATE SET checksum_sha256=excluded.checksum_sha256,"
            "size_bytes=excluded.size_bytes,state='live',updated_at=now(),"
            "retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until) "
            "WHERE storage_objects.state<>'deleting'",
            3, (const char *const[]){key, hash, size_text}, error) ||
         !lock_row(transaction,
            "WITH ref AS (INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) "
            "VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING RETURNING 1) "
            "SELECT 1 FROM ref UNION ALL SELECT 1 FROM storage_object_refs "
            "WHERE storage_key=$1 AND owner_type='workflow' AND owner_id=$2::uuid "
            "AND role='video_raw' LIMIT 1",
            2, (const char *const[]){key, workflow_id}, error))) goto done;

    if (!changed_one(transaction,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
        "SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object("
        "'stage',stage,'attempts',attempts+1,'previous_state',state,"
        "'previous_lease_until',lease_until,'lease_token',gen_random_uuid()) "
        "FROM vr2_jobs WHERE id=$1::uuid AND state='pending'",
        1, (const char *const[]){job_id}, error)) goto done;

    if (!changed_one(transaction,
        "UPDATE vr2_jobs SET state='succeeded',attempts=attempts+1,started_at=COALESCE(started_at,now()),"
        "result=jsonb_build_object('source','existing_asset','storage_key',$2::text,'sha256',$3::text,"
        "'size_bytes',$4::bigint),last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),"
        "updated_at=now() WHERE id=$1::uuid",
        4, (const char *const[]){job_id, key, hash, size_text}, error) ||
        !changed_one(transaction, "UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",
            1, (const char *const[]){workflow_id}, error) ||
        !changed_one(transaction,
            "UPDATE tasks SET status=CASE WHEN status IN ('created','ingested') "
            "THEN 'downloaded'::task_status ELSE status END,updated_at=CASE WHEN status IN ('created','ingested') "
            "THEN now() ELSE updated_at END WHERE id=$1::uuid", 1, args, error) ||
        !changed_one(transaction,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
            "SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result) "
            "FROM vr2_jobs WHERE id=$1::uuid", 1, (const char *const[]){job_id}, error) ||
        !changed_one(transaction,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
            "VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.succeeded','{}'::jsonb)",
            2, (const char *const[]){workflow_id, job_id}, error)) goto done;

    okay = vr_db_transaction_commit(transaction, error);
    transaction = NULL;
    *settled = okay;
done:
    if (descriptor >= 0) close(descriptor);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(asset);
    for (size_t index = 0U; index < FIELD_COUNT; ++index) free(fields[index]);
    return okay;
}
