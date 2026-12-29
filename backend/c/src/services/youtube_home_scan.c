#define _GNU_SOURCE

#include "videoroll/youtube_home_scan.h"

#include "videoroll/crypto.h"
#include "videoroll/download_runtime.h"
#include "videoroll/json.h"
#include "videoroll/secret_compat.h"
#include "videoroll/settings_youtube.h"
#include "videoroll/youtube_home_feed.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define VR_YOUTUBE_HOME_SETTINGS_KEY "youtube.settings"
#define VR_YOUTUBE_HOME_JSON_LIMIT (2U * 1024U * 1024U)

typedef struct {
    vr_db_pool *database;
    char owner[128];
    int64_t ttl_seconds;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t thread;
    bool stopping;
    bool lost;
    bool started;
} vr_home_lease;

typedef struct {
    char **created_task_ids;
    size_t created_task_count;
    char **workflow_ids;
    size_t workflow_count;
    size_t skipped_duplicates;
    size_t failed_count;
} vr_home_ingest_result;

static bool query(vr_db_pool *database, const char *sql, int parameter_count,
                  const char *const values[], vr_db_result **result,
                  vr_error *error) {
    return vr_db_query_params(database, sql, parameter_count, values, result, error);
}

static bool tx_query(vr_db_transaction *transaction, const char *sql,
                     int parameter_count, const char *const values[],
                     vr_db_result **result, vr_error *error) {
    return vr_db_transaction_query(transaction, sql, parameter_count,
                                   values, result, error);
}

static bool affected(vr_db_result *result, unsigned long *rows, vr_error *error) {
    if (!vr_db_result_affected_rows(result, rows)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database did not return an affected row count");
        return false;
    }
    return true;
}

static bool copy_column(vr_db_result *result, size_t row, size_t column,
                        char **output, vr_error *error) {
    const char *value;
    size_t length = 0U;
    char *copy;
    *output = NULL;
    if (vr_db_result_is_null(result, row, column)) return true;
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length == SIZE_MAX) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid text value");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy database text value");
        return false;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    *output = copy;
    return true;
}

static bool parse_digits(const char *text, size_t offset, size_t count, int *value) {
    size_t index;
    int parsed = 0;
    for (index = 0U; index < count; ++index) {
        char byte = text[offset + index];
        if (byte < '0' || byte > '9') return false;
        parsed = parsed * 10 + (int)(byte - '0');
    }
    *value = parsed;
    return true;
}

static bool parse_rfc3339_epoch(const char *text, int64_t *epoch) {
    struct tm value;
    time_t local_epoch;
    size_t cursor = 19U;
    int year;
    int month;
    int day;
    int hour;
    int minute;
    int second;
    int offset_sign = 0;
    int offset_hour = 0;
    int offset_minute = 0;
    int64_t parsed;
    if (text == NULL || strlen(text) < 20U || text[4] != '-' || text[7] != '-' ||
        (text[10] != 'T' && text[10] != 't') || text[13] != ':' ||
        text[16] != ':' ||
        !parse_digits(text, 0U, 4U, &year) ||
        !parse_digits(text, 5U, 2U, &month) ||
        !parse_digits(text, 8U, 2U, &day) ||
        !parse_digits(text, 11U, 2U, &hour) ||
        !parse_digits(text, 14U, 2U, &minute) ||
        !parse_digits(text, 17U, 2U, &second)) return false;
    while (text[cursor] == '.' || text[cursor] == ',') {
        ++cursor;
        while (text[cursor] >= '0' && text[cursor] <= '9') ++cursor;
        break;
    }
    if (text[cursor] == 'Z' || text[cursor] == 'z') {
        ++cursor;
    } else if (text[cursor] == '+' || text[cursor] == '-') {
        offset_sign = text[cursor] == '+' ? 1 : -1;
        ++cursor;
        if (!parse_digits(text, cursor, 2U, &offset_hour)) return false;
        cursor += 2U;
        if (text[cursor] == ':') ++cursor;
        if (!parse_digits(text, cursor, 2U, &offset_minute)) return false;
        cursor += 2U;
        if (offset_hour > 23 || offset_minute > 59) return false;
    } else {
        return false;
    }
    if (text[cursor] != '\0' || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 60) return false;
    memset(&value, 0, sizeof(value));
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = hour;
    value.tm_min = minute;
    value.tm_sec = second;
    local_epoch = timegm(&value);
    if (local_epoch == (time_t)-1 && year != 1969) return false;
    parsed = (int64_t)local_epoch -
             (int64_t)offset_sign * ((int64_t)offset_hour * 3600 +
                                     (int64_t)offset_minute * 60);
    *epoch = parsed;
    return true;
}

static bool random_uuid(char output[37], char compact[33], vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    unsigned char bytes[16];
    char raw[33];
    size_t index;
    size_t out = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to generate an operation identifier");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (index = 0U; index < sizeof(bytes); ++index) {
        raw[index * 2U] = hex[bytes[index] >> 4U];
        raw[index * 2U + 1U] = hex[bytes[index] & 0x0fU];
    }
    raw[32] = '\0';
    memcpy(compact, raw, sizeof(raw));
    for (index = 0U; index < 32U; ++index) {
        if (index == 8U || index == 12U || index == 16U || index == 20U)
            output[out++] = '-';
        output[out++] = raw[index];
    }
    output[out] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    vr_crypto_clear(raw, sizeof(raw));
    return true;
}

static int64_t lock_ttl(void) {
    const char *raw = getenv("YOUTUBE_HOME_SCAN_LOCK_TTL_SECONDS");
    char *end = NULL;
    long parsed;
    if (raw == NULL || raw[0] == '\0') return 900;
    parsed = strtol(raw, &end, 10);
    if (end == raw || *end != '\0') return 900;
    if (parsed < 30L) return 30;
    if (parsed > 3600L) return 3600;
    return (int64_t)parsed;
}

static bool acquire_scan_lease(vr_db_pool *database, const char *owner,
                               int64_t ttl, char **snapshot, vr_error *error) {
    static const char insert_sql[] =
        "INSERT INTO app_settings(key,value_json,version) VALUES($1,'{}'::jsonb,1) "
        "ON CONFLICT(key) DO NOTHING";
    static const char select_sql[] =
        "SELECT value_json::text,COALESCE(value_json->>'home_scan_lock_owner',''),"
        "COALESCE(value_json->>'home_scan_lock_until','') FROM app_settings "
        "WHERE key=$1 FOR UPDATE";
    static const char update_sql[] =
        "UPDATE app_settings SET value_json=value_json||jsonb_build_object("
        "'home_scan_lock_owner',$2::text,"
        "'home_scan_lock_until',to_char(timezone('UTC',clock_timestamp()+($3::bigint*interval '1 second')),'YYYY-MM-DD\"T\"HH24:MI:SS.US')||'Z',"
        "'home_scan_last_started_at',to_char(timezone('UTC',clock_timestamp()),'YYYY-MM-DD\"T\"HH24:MI:SS.US')||'Z'),"
        "version=version+1,updated_at=now() WHERE key=$1";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[3];
    char ttl_text[32];
    char *raw_settings = NULL;
    char *old_owner = NULL;
    char *old_until = NULL;
    int64_t expiration = 0;
    bool succeeded = false;
    *snapshot = NULL;
    (void)snprintf(ttl_text, sizeof(ttl_text), "%lld", (long long)ttl);
    parameters[0] = VR_YOUTUBE_HOME_SETTINGS_KEY;
    parameters[1] = owner;
    parameters[2] = ttl_text;
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!tx_query(transaction, insert_sql, 1, parameters,
                  &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!tx_query(transaction, select_sql, 1, parameters,
                  &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U ||
        !copy_column(result, 0U, 0U, &raw_settings, error) ||
        !copy_column(result, 0U, 1U, &old_owner, error) ||
        !copy_column(result, 0U, 2U, &old_until, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "YouTube settings row is unavailable");
        goto done;
    }
    if (old_owner != NULL && old_owner[0] != '\0' && old_until != NULL &&
        parse_rfc3339_epoch(old_until, &expiration) && expiration > (int64_t)time(NULL)) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "YOUTUBE_HOME_SCAN_ALREADY_RUNNING: another home scan is active");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (!tx_query(transaction, update_sql, 3, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    *snapshot = raw_settings;
    raw_settings = NULL;
    succeeded = true;
    vr_error_clear(error);

done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    free(raw_settings);
    free(old_owner);
    free(old_until);
    return succeeded;
}

static bool heartbeat_lease(vr_db_pool *database, const char *owner,
                            int64_t ttl, bool *still_owned, vr_error *error) {
    static const char select_sql[] =
        "SELECT COALESCE(value_json->>'home_scan_lock_owner','') FROM app_settings "
        "WHERE key=$1 FOR UPDATE";
    static const char update_sql[] =
        "UPDATE app_settings SET value_json=value_json||jsonb_build_object("
        "'home_scan_lock_until',to_char(timezone('UTC',clock_timestamp()+($2::bigint*interval '1 second')),"
        "'YYYY-MM-DD\"T\"HH24:MI:SS.US')||'Z'),"
        "version=version+1,updated_at=now() WHERE key=$1";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[2];
    char ttl_text[32];
    char *current_owner = NULL;
    bool succeeded = false;
    *still_owned = false;
    (void)snprintf(ttl_text, sizeof(ttl_text), "%lld", (long long)ttl);
    parameters[0] = VR_YOUTUBE_HOME_SETTINGS_KEY;
    parameters[1] = ttl_text;
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!tx_query(transaction, select_sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || !copy_column(result, 0U, 0U, &current_owner, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_NOT_FOUND, "YouTube Home scan lease row is missing");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (current_owner == NULL || strcmp(current_owner, owner) != 0) {
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        succeeded = true;
        goto done;
    }
    if (!tx_query(transaction, update_sql, 2, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    *still_owned = true;
    succeeded = true;
    vr_error_clear(error);

done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    free(current_owner);
    return succeeded;
}

static void *heartbeat_thread(void *argument) {
    vr_home_lease *lease = argument;
    int64_t seconds = lease->ttl_seconds / 3;
    struct timespec deadline;
    vr_error error;
    bool still_owned;
    if (seconds < 5) seconds = 5;
    if (seconds > 60) seconds = 60;
    (void)pthread_mutex_lock(&lease->mutex);
    for (;;) {
        int wait_result;
        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            lease->lost = true;
            break;
        }
        deadline.tv_sec += (time_t)seconds;
        wait_result = pthread_cond_timedwait(&lease->condition, &lease->mutex, &deadline);
        if (lease->stopping) break;
        if (wait_result != ETIMEDOUT) {
            if (wait_result != 0) lease->lost = true;
            if (wait_result != 0) break;
            continue;
        }
        (void)pthread_mutex_unlock(&lease->mutex);
        if (!heartbeat_lease(lease->database, lease->owner,
                             lease->ttl_seconds, &still_owned, &error) || !still_owned) {
            (void)pthread_mutex_lock(&lease->mutex);
            lease->lost = true;
            break;
        }
        (void)pthread_mutex_lock(&lease->mutex);
    }
    (void)pthread_mutex_unlock(&lease->mutex);
    return NULL;
}

static bool start_heartbeat(vr_home_lease *lease, vr_db_pool *database,
                            const char *owner, int64_t ttl, vr_error *error) {
    int result;
    memset(lease, 0, sizeof(*lease));
    lease->database = database;
    lease->ttl_seconds = ttl;
    (void)snprintf(lease->owner, sizeof(lease->owner), "%s", owner);
    result = pthread_mutex_init(&lease->mutex, NULL);
    if (result != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube Home scan lease heartbeat");
        return false;
    }
    result = pthread_cond_init(&lease->condition, NULL);
    if (result != 0) {
        (void)pthread_mutex_destroy(&lease->mutex);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube Home scan lease heartbeat");
        return false;
    }
    result = pthread_create(&lease->thread, NULL, heartbeat_thread, lease);
    if (result != 0) {
        (void)pthread_cond_destroy(&lease->condition);
        (void)pthread_mutex_destroy(&lease->mutex);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube Home scan lease heartbeat");
        return false;
    }
    lease->started = true;
    return true;
}

static bool stop_heartbeat(vr_home_lease *lease) {
    bool lost;
    if (!lease->started) return false;
    (void)pthread_mutex_lock(&lease->mutex);
    lease->stopping = true;
    (void)pthread_cond_signal(&lease->condition);
    (void)pthread_mutex_unlock(&lease->mutex);
    (void)pthread_join(lease->thread, NULL);
    (void)pthread_mutex_lock(&lease->mutex);
    lost = lease->lost;
    (void)pthread_mutex_unlock(&lease->mutex);
    (void)pthread_cond_destroy(&lease->condition);
    (void)pthread_mutex_destroy(&lease->mutex);
    lease->started = false;
    return lost;
}

static bool owns_active_lease(vr_db_pool *database, const char *owner,
                              bool *owned, vr_error *error) {
    static const char sql[] =
        "SELECT COALESCE(value_json->>'home_scan_lock_owner',''),"
        "COALESCE(value_json->>'home_scan_lock_until','') FROM app_settings WHERE key=$1";
    const char *parameters[] = {VR_YOUTUBE_HOME_SETTINGS_KEY};
    vr_db_result *result = NULL;
    char *current_owner = NULL;
    char *current_until = NULL;
    int64_t expiration = 0;
    bool succeeded = false;
    *owned = false;
    if (!query(database, sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) == 1U) {
        if (!copy_column(result, 0U, 0U, &current_owner, error) ||
            !copy_column(result, 0U, 1U, &current_until, error)) goto done;
        *owned = current_owner != NULL && strcmp(current_owner, owner) == 0 &&
                 current_until != NULL && parse_rfc3339_epoch(current_until, &expiration) &&
                 expiration > (int64_t)time(NULL);
    }
    succeeded = true;
    vr_error_clear(error);

done:
    if (result != NULL) vr_db_result_free(result);
    free(current_owner);
    free(current_until);
    return succeeded;
}

static bool build_json_string_array(const char *const values[], size_t count,
                                    size_t max_items, size_t max_characters,
                                    const char ***out_values, size_t **out_lengths,
                                    vr_error *error) {
    const char **array_values;
    size_t *lengths;
    size_t index;
    size_t actual_count = count < max_items ? count : max_items;
    array_values = calloc(actual_count == 0U ? 1U : actual_count, sizeof(*array_values));
    lengths = calloc(actual_count == 0U ? 1U : actual_count, sizeof(*lengths));
    if (array_values == NULL || lengths == NULL) {
        free(array_values);
        free(lengths);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube Home scan response");
        return false;
    }
    for (index = 0U; index < actual_count; ++index) {
        size_t length = strlen(values[index]);
        if (max_characters != 0U) {
            size_t cursor = 0U;
            size_t characters = 0U;
            while (cursor < length && characters < max_characters) {
                unsigned char byte = (unsigned char)values[index][cursor];
                size_t width = byte < 0x80U ? 1U :
                    (byte >= 0xc2U && byte <= 0xdfU) ? 2U :
                    (byte >= 0xe0U && byte <= 0xefU) ? 3U :
                    (byte >= 0xf0U && byte <= 0xf4U) ? 4U : 1U;
                if (width > length - cursor) width = 1U;
                cursor += width;
                ++characters;
            }
            length = cursor;
        }
        array_values[index] = values[index];
        lengths[index] = length;
    }
    *out_values = array_values;
    *out_lengths = lengths;
    return true;
}

typedef struct {int64_t sec;long nano;} due_time;
static bool due_clock(due_time *);
static bool due_text(due_time,char out[40]);
static bool due_timeout(vr_db_transaction *tx,vr_error *error){
    vr_db_result *r=NULL;
    bool ok=tx_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&r,error);
    vr_db_result_free(r);return ok;
}
static bool finish_scan(vr_db_pool *database, const char *owner,
                        const vr_youtube_home_feed *feed,
                        const vr_home_ingest_result *ingested,
                        const char *failure,bool strict_clock, vr_error *error) {
    static const char select_sql[] =
        "SELECT COALESCE(value_json->>'home_scan_lock_owner','') FROM app_settings "
        "WHERE key=$1 FOR UPDATE";
    static const char update_sql[] =
        "UPDATE app_settings SET value_json=((value_json-'home_scan_lock_owner'"
        "-'home_scan_lock_until')-CASE WHEN $3::boolean THEN 'home_scan_last_error' ELSE '' END)"
        "||jsonb_build_object('home_scan_last_finished_at',COALESCE($5::text,"
        "to_char(timezone('UTC',clock_timestamp()),'YYYY-MM-DD\"T\"HH24:MI:SS.US')||'Z'))"
        "||$2::jsonb,version=version+1,updated_at=now() WHERE key=$1 "
        "AND value_json->>'home_scan_lock_owner'=$4";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_json_document *patch = NULL;
    char *patch_json = NULL;
    size_t patch_length = 0U;
    size_t index;
    const char *parameters[5];
    char finished_at[40];
    char *current_owner = NULL;
    unsigned long changed = 0UL;
    bool clear_error = failure == NULL && ingested->failed_count == 0U;
    bool succeeded = false;
    const char **log_values = NULL;
    const char **sample_urls = NULL;
    size_t sample_count;
    char sample_storage[5][sizeof("https://www.youtube.com/watch?v=") + 11U];
    size_t log_count = feed == NULL ? 0U : feed->stats.log_line_count;
    if (log_count > 40U) log_count = 40U;
    sample_count = feed == NULL ? 0U : feed->video_count;
    if (sample_count > 5U) sample_count = 5U;
    log_values = calloc(log_count == 0U ? 1U : log_count, sizeof(*log_values));
    sample_urls = calloc(sample_count == 0U ? 1U : sample_count, sizeof(*sample_urls));
    if (log_values == NULL || sample_urls == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to save YouTube Home scan history");
        goto done;
    }
    for (index = 0U; index < log_count; ++index) log_values[index] = feed->stats.log_lines[index];
    for (index = 0U; index < sample_count; ++index) {
        (void)snprintf(sample_storage[index], sizeof(sample_storage[index]),
                       "https://www.youtube.com/watch?v=%s", feed->videos[index].id);
        sample_urls[index] = sample_storage[index];
    }
    if (!vr_json_parse("{}", 2U, 2U, &patch, error)) goto done;
    {
        int64_t started_count = (int64_t)ingested->workflow_count;
        int64_t discovered_count = (int64_t)(feed == NULL ? 0U : feed->video_count);
        int64_t skipped_count = (int64_t)ingested->skipped_duplicates;
        int64_t failed_count = (int64_t)ingested->failed_count;
        int64_t candidate_count = (int64_t)(feed == NULL ? 0U : feed->stats.candidate_count);
        int64_t shorts_count = (int64_t)(feed == NULL ? 0U : feed->stats.explicit_shorts_count);
        int64_t known_count = (int64_t)(feed == NULL ? 0U : feed->stats.known_duration_count);
        int64_t unknown_count = (int64_t)(feed == NULL ? 0U : feed->stats.unknown_duration_count);
        int64_t below_count = (int64_t)(feed == NULL ? 0U : feed->stats.below_min_duration_count);
        int64_t kept_count = (int64_t)(feed == NULL ? 0U : feed->stats.kept_unknown_duration_count);
        int64_t eligible_count = (int64_t)(feed == NULL ? 0U : feed->stats.eligible_count);
        if (!vr_json_object_set_i64(patch, "home_scan_last_discovered_count", discovered_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_started_count", started_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_skipped_duplicates", skipped_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_failed_count", failed_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_candidate_count", candidate_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_explicit_shorts_count", shorts_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_known_duration_count", known_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_unknown_duration_count", unknown_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_below_min_duration_count", below_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_kept_unknown_duration_count", kept_count, error) ||
            !vr_json_object_set_i64(patch, "home_scan_last_eligible_count", eligible_count, error)) goto done;
    }
    {
        const char **line_values = NULL;
        size_t *line_lengths = NULL;
        const char **url_values = NULL;
        size_t *url_lengths = NULL;
        if (!build_json_string_array(log_values, log_count, 40U, 240U,
                                     &line_values, &line_lengths, error) ||
            !build_json_string_array(sample_urls, sample_count, 10U, 2048U,
                                     &url_values, &url_lengths, error)) {
            free(line_values);
            free(line_lengths);
            free(url_values);
            free(url_lengths);
            goto done;
        }
        if (!vr_json_object_set_string_array(patch, "home_scan_last_log_lines",
                                             line_values, line_lengths, log_count, error) ||
            !vr_json_object_set_string_array(patch, "home_scan_last_sample_urls",
                                             url_values, url_lengths, sample_count, error)) {
            free(line_values);
            free(line_lengths);
            free(url_values);
            free(url_lengths);
            goto done;
        }
        free(line_values);
        free(line_lengths);
        free(url_values);
        free(url_lengths);
    }
    if (failure != NULL) {
        if (!vr_json_object_set_string(patch, "home_scan_last_error", failure,
                                       strlen(failure), error)) goto done;
    } else if (ingested->failed_count != 0U) {
        static const char partial[] = "one or more YouTube Home candidates could not be enqueued";
        if (!vr_json_object_set_string(patch, "home_scan_last_error", partial,
                                       sizeof(partial) - 1U, error)) goto done;
    }
    if (!vr_json_write(patch, &patch_json, &patch_length, error)) goto done;
    (void)patch_length;
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if(strict_clock){
        if(!due_timeout(transaction,error)||!tx_query(transaction,
            "SELECT COALESCE(value_json->'home_scan_lock_owner'=to_jsonb($2::text),false)"
            " FROM app_settings WHERE key=$1 FOR UPDATE",2,
            (const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY,owner},&result,error))goto done;
        const char *match=vr_db_result_rows(result)==1U?vr_db_result_value(result,0U,0U,NULL):NULL;
        if(!match||strcmp(match,"t")){
            vr_error_set(error,VR_ERROR_CONFLICT,"YouTube Home scan lease lost before finish");
            goto done;
        }
    }else{
        const char *select_values[] = {VR_YOUTUBE_HOME_SETTINGS_KEY};
        if (!tx_query(transaction, select_sql, 1, select_values, &result, error)) goto done;
        if (vr_db_result_rows(result) != 1U || !copy_column(result, 0U, 0U, &current_owner, error)) {
            if (error != NULL && error->code == VR_ERROR_NONE)
                vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
            goto done;
        }
        if (current_owner == NULL || strcmp(current_owner, owner) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
            goto done;
        }
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = VR_YOUTUBE_HOME_SETTINGS_KEY;
    parameters[1] = patch_json;
    parameters[2] = clear_error ? "true" : "false";
    parameters[3] = owner;
    parameters[4] = NULL;
    if(strict_clock){
        due_time now;
        if(!due_clock(&now)||!due_text(now,finished_at)){
            vr_error_set(error,VR_ERROR_INTERNAL,"YouTube Home finish clock unavailable");
            goto done;
        }
        parameters[4]=finished_at;
    }
    if (!tx_query(transaction, update_sql, 5, parameters, &result, error) ||
        !affected(result, &changed, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (changed != 1UL) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = true;
    vr_error_clear(error);

done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_json_document_free(patch);
    free(patch_json);
    free(current_owner);
    free(log_values);
    free(sample_urls);
    return succeeded;
}

static bool due_owned_tx(vr_db_transaction *,const char *owner,bool *held,vr_error *);
static bool strict_home_lease(vr_db_transaction *tx,const char *owner,bool *lost,vr_error *e){
    if(!owner)return true;
    bool held=false;
    if(!due_owned_tx(tx,owner,&held,e))return false;
    if(!held){
        if(lost)*lost=true;
        vr_error_set(e,VR_ERROR_CONFLICT,"YouTube home scan lease lost; refusing new workflows");
        return false;
    }
    return true;
}
/* The owner-fenced path only reports a successful new workflow
 * after every required insert/update proves exactly one affected row.
 * A suppressed trigger or operation_key conflict rolls the item back;
 * historical manual savepoint/receipt behavior remains unchanged. */
static bool strict_home_affected(const char *owner,vr_db_result *r,vr_error *e){
    if(!owner)return true;
    unsigned long rows=0;
    if(!affected(r,&rows,e))return false;
    if(rows!=1UL){
        vr_error_set(e,VR_ERROR_INTERNAL,"YouTube Home intake required row was not persisted");
        return false;
    }
    return true;
}
static bool create_home_task(vr_db_pool *database, const char *video_id,
                             bool *duplicate, char task_id[37],
                             char workflow_id[37], bool *workflow_started,
                             const char *strict_owner,bool *lease_lost,vr_error *error) {
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))";
    static const char duplicate_sql[] =
        "SELECT task_id::text FROM ingested_videos WHERE platform='youtube' AND source_id=$1";
    static const char task_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,"
        "origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count) "
        "VALUES($1,'youtube'::source_type,$2,'authorized'::source_license,'created'::task_status,"
        "0,'youtube_home_scan',$3,0,$4,NULL,0)";
    static const char ingest_sql[] =
        "INSERT INTO ingested_videos(id,platform,source_id,task_id,published_at) "
        "VALUES($1,'youtube',$2,$3,NULL) ON CONFLICT(platform,source_id) DO NOTHING";
    static const char owner_sql[] =
        "UPDATE tasks SET runtime_owner='rust',runtime_origin='youtube_auto' WHERE id=$1";
    static const char workflow_sql[] =
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
        "VALUES($1,$2,1,'running','download',$3::jsonb)";
    static const char inbox_sql[] =
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        "request_json,max_attempts,runtime_engine) VALUES($1,$2,$3,'download',1,$4,'{}'::jsonb,4,'rust-v2') "
        "ON CONFLICT(operation_key) DO NOTHING";
    static const char event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
        "VALUES($1,$2,NULL,'workflow.started',$3::jsonb)";
    static const char savepoint_sql[] = "SAVEPOINT home_scan_enqueue";
    static const char rollback_savepoint_sql[] = "ROLLBACK TO SAVEPOINT home_scan_enqueue";
    static const char release_savepoint_sql[] = "RELEASE SAVEPOINT home_scan_enqueue";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char task_uuid[37];
    char task_compact[33];
    char workflow_uuid[37];
    char workflow_compact[33];
    char insert_uuid[37];
    char insert_compact[33];
    char origin_run_uuid[37];
    char origin_run_compact[33];
    char source_url[96];
    char created_by[128];
    char advisory_key[64];
    char operation_key[128];
    char event_details[96];
    const char *values[4];
    unsigned long inserted = 0UL;
    bool enqueue_failed = false;
    bool succeeded = false;
    *duplicate = false;
    *workflow_started = false;
    if(lease_lost)*lease_lost=false;
    task_id[0] = '\0';
    workflow_id[0] = '\0';
    if (!random_uuid(task_uuid, task_compact, error) ||
        !random_uuid(workflow_uuid, workflow_compact, error) ||
        !random_uuid(insert_uuid, insert_compact, error) ||
        !random_uuid(origin_run_uuid, origin_run_compact, error)) return false;
    (void)snprintf(source_url, sizeof(source_url), "https://www.youtube.com/watch?v=%s", video_id);
    (void)snprintf(created_by, sizeof(created_by),
                   "youtube_home_scan;auto_publish=;run_id=%s", origin_run_compact);
    (void)snprintf(advisory_key, sizeof(advisory_key), "youtube:%s", video_id);
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if(strict_owner&&(!due_timeout(transaction,error)||!strict_home_lease(transaction,strict_owner,lease_lost,error)))goto done;
    values[0] = advisory_key;
    if (!tx_query(transaction, advisory_sql, 1, values, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if(strict_owner&&!strict_home_lease(transaction,strict_owner,lease_lost,error))goto done;
    values[0] = video_id;
    if (!tx_query(transaction, duplicate_sql, 1, values, &result, error)) goto done;
    if (vr_db_result_rows(result) != 0U) {
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        *duplicate = true;
        succeeded = true;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    values[0] = task_uuid;
    values[1] = source_url;
    values[2] = origin_run_compact;
    values[3] = created_by;
    if (!tx_query(transaction, task_sql, 4, values, &result, error)||
        !strict_home_affected(strict_owner,result,error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    values[0] = insert_uuid;
    values[1] = video_id;
    values[2] = task_uuid;
    if (!tx_query(transaction, ingest_sql, 3, values, &result, error) ||
        !affected(result, &inserted, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (inserted != 1UL) {
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        if(strict_owner){
            /* Original Rust rolls back losing intake and loads the winner. */
            if(!vr_db_transaction_begin(database,&transaction,error)||!due_timeout(transaction,error)||
                !strict_home_lease(transaction,strict_owner,lease_lost,error)||
                !tx_query(transaction,duplicate_sql,1,(const char *const[]){video_id},&result,error)||
                vr_db_result_rows(result)!=1U)goto done;
            vr_db_result_free(result);result=NULL;
            vr_db_transaction_rollback(transaction);transaction=NULL;
        }
        *duplicate = true;
        succeeded = true;
        goto done;
    }
    values[0] = task_uuid;
    if (!tx_query(transaction, owner_sql, 1, values, &result, error)||
        !strict_home_affected(strict_owner,result,error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    /* Historical manual adapter retains its savepoint behavior. Rust Home
     * scheduler scan=None is atomic; use the strict owned continuation. */
    if(!strict_owner){
        if (!tx_query(transaction, savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
    if (!random_uuid(workflow_uuid, workflow_compact, error) ||
        !random_uuid(insert_uuid, insert_compact, error)) goto done;
    {
        static const char configuration[] =
            "{\"origin\":\"youtube_home_scan\",\"legacy_auto_runtime_profile\":true}";
        values[0] = workflow_uuid;
        values[1] = task_uuid;
        values[2] = configuration;
        if (!tx_query(transaction, workflow_sql, 3, values, &result, error)||
            !strict_home_affected(strict_owner,result,error)) {
            enqueue_failed = true;
        } else {
            vr_db_result_free(result);
            result = NULL;
        }
    }
    if (!enqueue_failed) {
        (void)snprintf(operation_key, sizeof(operation_key),
                       "vr2:%s:download:1", workflow_uuid);
        values[0] = insert_uuid;
        values[1] = workflow_uuid;
        values[2] = task_uuid;
        values[3] = operation_key;
        if (!tx_query(transaction, inbox_sql, 4, values, &result, error)||
            !strict_home_affected(strict_owner,result,error)) {
            enqueue_failed = true;
        } else {
            vr_db_result_free(result);
            result = NULL;
        }
    }
    if (!enqueue_failed) {
        if (!random_uuid(insert_uuid, insert_compact, error)) goto done;
        (void)snprintf(event_details, sizeof(event_details),
                       "{\"generation\":1,\"video_id\":\"%s\"}", video_id);
        values[0] = insert_uuid;
        values[1] = workflow_uuid;
        values[2] = event_details;
        if (!tx_query(transaction, event_sql, 3, values, &result, error)||
            !strict_home_affected(strict_owner,result,error)) {
            enqueue_failed = true;
        } else {
            vr_db_result_free(result);
            result = NULL;
        }
    }
    if (enqueue_failed) {
        if(strict_owner)goto done; /* rollback task, ingest, workflow, job, event */
        vr_error enqueue_error = *error;
        if (!tx_query(transaction, rollback_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
        if (!tx_query(transaction, release_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
        *error = enqueue_error;
    } else if(!strict_owner) {
        if (!tx_query(transaction, release_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
    if(strict_owner&&!strict_home_lease(transaction,strict_owner,lease_lost,error))goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    (void)snprintf(task_id, 37U, "%s", task_uuid);
    if (!enqueue_failed) {
        (void)snprintf(workflow_id, 37U, "%s", workflow_uuid);
        *workflow_started = true;
    }
    succeeded = true;
    vr_error_clear(error);

done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_crypto_clear(task_compact, sizeof(task_compact));
    vr_crypto_clear(workflow_compact, sizeof(workflow_compact));
    vr_crypto_clear(insert_compact, sizeof(insert_compact));
    vr_crypto_clear(origin_run_compact, sizeof(origin_run_compact));
    return succeeded;
}

static void clear_ingest_result(vr_home_ingest_result *result) {
    size_t index;
    for (index = 0U; index < result->created_task_count; ++index)
        free(result->created_task_ids[index]);
    for (index = 0U; index < result->workflow_count; ++index)
        free(result->workflow_ids[index]);
    free(result->created_task_ids);
    free(result->workflow_ids);
    memset(result, 0, sizeof(*result));
}

static bool append_id(char **values, size_t capacity, size_t *count,
                      const char *value, vr_error *error) {
    if (*count >= capacity) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube Home scan result exceeded its candidate limit");
        return false;
    }
    values[*count] = strdup(value);
    if (values[*count] == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube Home scan response");
        return false;
    }
    ++*count;
    return true;
}

static bool build_response(const vr_youtube_home_feed *feed,
                           const vr_home_ingest_result *ingested,
                           char **json, size_t *json_length,
                           vr_error *error) {
    vr_json_document *response = NULL;
    const char **created = NULL;
    const char **started = NULL;
    const char **logs = NULL;
    const char **sample_urls = NULL;
    size_t *created_lengths = NULL;
    size_t *started_lengths = NULL;
    size_t *log_lengths = NULL;
    size_t *sample_lengths = NULL;
    char **owned_samples = NULL;
    size_t sample_count = feed->video_count < 5U ? feed->video_count : 5U;
    size_t index;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    created = calloc(ingested->created_task_count == 0U ? 1U : ingested->created_task_count, sizeof(*created));
    started = calloc(ingested->workflow_count == 0U ? 1U : ingested->workflow_count, sizeof(*started));
    logs = calloc(feed->stats.log_line_count == 0U ? 1U : feed->stats.log_line_count, sizeof(*logs));
    sample_urls = calloc(sample_count == 0U ? 1U : sample_count, sizeof(*sample_urls));
    created_lengths = calloc(ingested->created_task_count == 0U ? 1U : ingested->created_task_count, sizeof(*created_lengths));
    started_lengths = calloc(ingested->workflow_count == 0U ? 1U : ingested->workflow_count, sizeof(*started_lengths));
    log_lengths = calloc(feed->stats.log_line_count == 0U ? 1U : feed->stats.log_line_count, sizeof(*log_lengths));
    sample_lengths = calloc(sample_count == 0U ? 1U : sample_count, sizeof(*sample_lengths));
    owned_samples = calloc(sample_count == 0U ? 1U : sample_count, sizeof(*owned_samples));
    if (created == NULL || started == NULL || logs == NULL || sample_urls == NULL ||
        created_lengths == NULL || started_lengths == NULL || log_lengths == NULL ||
        sample_lengths == NULL || owned_samples == NULL ||
        !vr_json_parse("{}", 2U, 2U, &response, error)) goto done;
    for (index = 0U; index < ingested->created_task_count; ++index) {
        created[index] = ingested->created_task_ids[index];
        created_lengths[index] = strlen(created[index]);
    }
    for (index = 0U; index < ingested->workflow_count; ++index) {
        started[index] = ingested->workflow_ids[index];
        started_lengths[index] = strlen(started[index]);
    }
    for (index = 0U; index < feed->stats.log_line_count; ++index) {
        logs[index] = feed->stats.log_lines[index];
        log_lengths[index] = strlen(logs[index]);
    }
    for (index = 0U; index < sample_count; ++index) {
        size_t length = sizeof("https://www.youtube.com/watch?v=") + 10U;
        owned_samples[index] = malloc(length + 1U);
        if (owned_samples[index] == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube Home scan response");
            goto done;
        }
        (void)snprintf(owned_samples[index], length + 1U,
                       "https://www.youtube.com/watch?v=%s", feed->videos[index].id);
        sample_urls[index] = owned_samples[index];
        sample_lengths[index] = strlen(owned_samples[index]);
    }
#define SET_COUNT(name, value) \
    if (!vr_json_object_set_i64(response, (name), (int64_t)(value), error)) goto done
    SET_COUNT("discovered_count", feed->video_count);
    SET_COUNT("skipped_duplicates", ingested->skipped_duplicates);
    SET_COUNT("failed_count", ingested->failed_count);
    SET_COUNT("candidate_count", feed->stats.candidate_count);
    SET_COUNT("explicit_shorts_count", feed->stats.explicit_shorts_count);
    SET_COUNT("known_duration_count", feed->stats.known_duration_count);
    SET_COUNT("unknown_duration_count", feed->stats.unknown_duration_count);
    SET_COUNT("below_min_duration_count", feed->stats.below_min_duration_count);
    SET_COUNT("kept_unknown_duration_count", feed->stats.kept_unknown_duration_count);
    SET_COUNT("eligible_count", feed->stats.eligible_count);
    SET_COUNT("min_duration_seconds", feed->stats.min_duration_seconds);
#undef SET_COUNT
    if (!vr_json_object_set_string_array(response, "created_task_ids", created,
                                         created_lengths, ingested->created_task_count, error) ||
        !vr_json_object_set_string_array(response, "started_pipeline_job_ids", started,
                                         started_lengths, ingested->workflow_count, error) ||
        !vr_json_object_set_string_array(response, "log_lines", logs,
                                         log_lengths, feed->stats.log_line_count, error) ||
        !vr_json_object_set_string_array(response, "sample_urls", sample_urls,
                                         sample_lengths, sample_count, error) ||
        !vr_json_write(response, json, json_length, error)) goto done;
    succeeded = true;

done:
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    for (index = 0U; index < sample_count; ++index) free(owned_samples == NULL ? NULL : owned_samples[index]);
    free(owned_samples);
    free(created);
    free(started);
    free(logs);
    free(sample_urls);
    free(created_lengths);
    free(started_lengths);
    free(log_lengths);
    free(sample_lengths);
    vr_json_document_free(response);
    return succeeded;
}

static bool acquire_due_scan_lease(vr_db_pool *, const char *, int64_t,
                                   char **, vr_error *);

static bool home_scan_run(vr_db_pool *database, const vr_config *config,
                          bool force, bool *ran, char **json, size_t *json_length,
                          vr_error *error) {
    vr_youtube_home_feed feed;
    vr_home_ingest_result ingested;
    vr_home_lease lease;
    char *snapshot = NULL;
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    size_t limit = 10U;
    bool long_only = false;
    uint64_t minimum = 180U;
    char owner_uuid[37];
    char owner_compact[33];
    char owner[128];
    size_t index;
    bool lease_started = false;
    bool feed_loaded = false;
    bool acquired = false;
    bool succeeded = false;
    const char *finish_error = NULL;
    *json = NULL;
    *json_length = 0U;
    *ran = false;
    memset(&feed, 0, sizeof(feed));
    memset(&ingested, 0, sizeof(ingested));
    memset(&lease, 0, sizeof(lease));
    if (database == NULL || config == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube Home scan requires database configuration");
        return false;
    }
    if (!force) {
        bool paused = false;
        if (!vr_download_queue_paused(database, &paused, error)) goto done;
        if (paused) return true;
    }
    if (!random_uuid(owner_uuid, owner_compact, error)) goto done;
    (void)snprintf(owner, sizeof(owner), "youtube-router:c:%ld:%s",
                   (long)getpid(), owner_compact);
    const int64_t ttl = lock_ttl();
    if (!(force ? acquire_scan_lease(database, owner, ttl, &snapshot, error) :
                  acquire_due_scan_lease(database, owner, ttl, &snapshot, error))) goto done;
    if (snapshot == NULL) {
        succeeded = true;
        goto done;
    }
    acquired = true;
    if (!start_heartbeat(&lease, database, owner, ttl, error)) goto execute_done;
    lease_started = true;
    if (!vr_settings_youtube_scan_input_json(config, snapshot, strlen(snapshot),
                                             &cookies, &cookies_length,
                                             &proxy, &proxy_length, &limit,
                                             &long_only, &minimum, error)) goto execute_done;
    if (!vr_youtube_home_feed_fetch(cookies, proxy, limit, long_only,
                                    minimum, &feed, error)) goto execute_done;
    feed_loaded = true;
    {
        bool owned = false;
        if (!owns_active_lease(database, owner, &owned, error)) goto execute_done;
        if (!owned) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "YouTube home scan lease lost; refusing new workflows");
            goto execute_done;
        }
    }
    ingested.created_task_ids = calloc(feed.video_count == 0U ? 1U : feed.video_count,
                                       sizeof(*ingested.created_task_ids));
    ingested.workflow_ids = calloc(feed.video_count == 0U ? 1U : feed.video_count,
                                   sizeof(*ingested.workflow_ids));
    if (ingested.created_task_ids == NULL || ingested.workflow_ids == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube Home scan result");
        goto execute_done;
    }
    for (index = 0U; index < feed.video_count; ++index) {
        bool owned = false;
        bool duplicate = false;
        bool workflow_started = false;
        char task_id[37];
        char workflow_id[37];
        vr_error item_error;
        if (!owns_active_lease(database, owner, &owned, error)) goto execute_done;
        if (!owned) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "YouTube home scan lease lost; refusing new workflows");
            goto execute_done;
        }
        bool lost = false;
        if (!create_home_task(database, feed.videos[index].id, &duplicate,
                              task_id, workflow_id, &workflow_started,
                              force ? NULL : owner, &lost, &item_error)) {
            if (lost) {
                if (error) *error = item_error;
                goto execute_done;
            }
            ++ingested.failed_count;
            continue;
        }
        if (duplicate) {
            ++ingested.skipped_duplicates;
            continue;
        }
        if (!append_id(ingested.created_task_ids, feed.video_count,
                       &ingested.created_task_count, task_id, error)) goto execute_done;
        if (workflow_started &&
            !append_id(ingested.workflow_ids, feed.video_count,
                       &ingested.workflow_count, workflow_id, error)) goto execute_done;
    }
    if (!build_response(&feed, &ingested, json, json_length, error)) goto execute_done;
    vr_error_clear(error);
    succeeded = true;

execute_done:
    if (lease_started) {
        bool lease_lost = stop_heartbeat(&lease);
        lease_started = false;
        if (lease_lost) {
            vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
            free(*json);
            *json = NULL;
            *json_length = 0U;
            succeeded = false;
        }
    }
    if (acquired) {
        if (error != NULL && error->code == VR_ERROR_INVALID_ARGUMENT)
            finish_error = "YouTube Home scan input or Cookie configuration rejected";
        else if (error != NULL && error->code == VR_ERROR_CONFLICT)
            finish_error = "YouTube Home scan lost exclusive lease";
        else if (!succeeded)
            finish_error = "YouTube Home scan failed";
        vr_home_ingest_result empty = {0};
        bool keep_history = force || succeeded;
        vr_error finish_result = {0};
        if (!finish_scan(database, owner, feed_loaded && keep_history ? &feed : NULL,
                          keep_history ? &ingested : &empty, finish_error, !force, &finish_result)) {
            if (error) *error = finish_result;
            free(*json);
            *json = NULL;
            *json_length = 0U;
            succeeded = false;
        }
    }

done:
    if (lease_started) (void)stop_heartbeat(&lease);
    if (feed_loaded) vr_youtube_home_feed_clear(&feed);
    clear_ingest_result(&ingested);
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    free(snapshot);
    vr_crypto_clear(owner_compact, sizeof(owner_compact));
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    *ran = succeeded && acquired;
    return succeeded;
}

bool vr_youtube_home_scan_run_json(vr_db_pool *database, const vr_config *config,
                                   char **json, size_t *json_length, vr_error *error) {
    bool ran;
    return home_scan_run(database, config, true, &ran, json, json_length, error);
}

bool vr_youtube_home_scan_run_due(vr_db_pool *database, const vr_config *config,
                                  bool *ran, vr_error *error) {
    vr_error local_error;
    if (error == NULL) error = &local_error;
    if (ran == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube Home tick requires an output");
        return false;
    }
    vr_error_clear(error);
    char *json = NULL;
    size_t length = 0U;
    bool ok = home_scan_run(database, config, false, ran, &json, &length, error);
    free(json);
    return ok;
}

/* B123 isolated due continuation. No cookies, proxy, raw settings, feed
 * retrieval, external requests, thread or worker registration. Only the
 * original queue/lease/options keys are projected from settings. */
struct vr_youtube_home_due {
    vr_db_pool *database;
    char owner[128];
    int64_t ttl;
    vr_youtube_home_due_options options;
    bool consumed;
};
static bool due_runtime_enabled(void){
#if defined(VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY == 1
    return true;
#else
    return false;
#endif
}
static bool due_gate(const vr_youtube_home_due_gate *g){
    return due_runtime_enabled()&&g&&g->owned_database_validated&&g->isolated_synthetic_feed;
}
static bool due_active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool due_clock(due_time *out){
    struct timespec t;
    if(clock_gettime(CLOCK_REALTIME,&t)||t.tv_nsec<0||t.tv_nsec>=1000000000L)return false;
    out->sec=(int64_t)t.tv_sec;out->nano=t.tv_nsec;return true;
}
static int due_cmp(due_time a,due_time b){return a.sec==b.sec?(a.nano>b.nano)-(a.nano<b.nano):(a.sec>b.sec)-(a.sec<b.sec);}
/* Strict conventional RFC3339, leap seconds/exotic year/invalid history held.
 * Compare full nanos, not old manual second-only parser. */
static bool due_parse(const char *s,due_time *out){
    if(!s)return false;
    size_t n=strlen(s);int year,month,day,hour,minute,second;
    if(n<20U||n>64U||s[4]!='-'||s[7]!='-'||(s[10]!='T'&&s[10]!='t')||s[13]!=':'||s[16]!=':'||
       !parse_digits(s,0U,4U,&year)||!parse_digits(s,5U,2U,&month)||!parse_digits(s,8U,2U,&day)||
       !parse_digits(s,11U,2U,&hour)||!parse_digits(s,14U,2U,&minute)||!parse_digits(s,17U,2U,&second)||
       year<1||month<1||month>12||day<1||day>31||hour>23||minute>59||second>59)return false;
    size_t i=19U,count=0;long nano=0;
    if(s[i]=='.'){
        ++i;
        while(i<n&&s[i]>='0'&&s[i]<='9'){
            if(count==9U)return false;
            nano=nano*10L+(long)(s[i++]-'0');++count;
        }
        if(!count)return false;
        while(count++<9U)nano*=10L;
    }
    int sign=0,oh=0,om=0;
    if(i+1U==n&&(s[i]=='Z'||s[i]=='z'))++i;
    else if(i+6U==n&&(s[i]=='+'||s[i]=='-')&&s[i+3U]==':'&&
        parse_digits(s,i+1U,2U,&oh)&&parse_digits(s,i+4U,2U,&om)&&oh<=23&&om<=59){
        sign=s[i]=='+'?1:-1;i+=6U;
    }else return false;
    if(i!=n)return false;
    struct tm t={0};t.tm_year=year-1900;t.tm_mon=month-1;t.tm_mday=day;t.tm_hour=hour;t.tm_min=minute;t.tm_sec=second;
    time_t epoch=timegm(&t);
    if(t.tm_year!=year-1900||t.tm_mon!=month-1||t.tm_mday!=day||t.tm_hour!=hour||t.tm_min!=minute||t.tm_sec!=second)return false;
    *out=(due_time){(int64_t)epoch-(int64_t)sign*((int64_t)oh*3600+(int64_t)om*60),nano};return true;
}
static bool due_text(due_time t,char out[40]){
    time_t sec=(time_t)t.sec;struct tm tm;
    if((int64_t)sec!=t.sec||!gmtime_r(&sec,&tm)||tm.tm_year<-1899||tm.tm_year>8099)return false;
    char base[24];if(strftime(base,sizeof(base),"%Y-%m-%dT%H:%M:%S",&tm)!=19U)return false;
    int n;
    if(!t.nano)n=snprintf(out,40,"%s+00:00",base);
    else if(t.nano%1000000L==0)n=snprintf(out,40,"%s.%03ld+00:00",base,t.nano/1000000L);
    else if(t.nano%1000L==0)n=snprintf(out,40,"%s.%06ld+00:00",base,t.nano/1000L);
    else n=snprintf(out,40,"%s.%09ld+00:00",base,t.nano);
    return n>0&&n<40;
}
static bool due_bool(vr_db_result *r,size_t col,bool *out){
    const char *s=vr_db_result_value(r,0U,col,NULL);
    if(!s||(strcmp(s,"t")&&strcmp(s,"f")))return false;
    *out=!strcmp(s,"t");return true;
}
static int64_t due_i64(const char *s,int64_t fallback){
    if(!s||!*s)return fallback;
    const char *p=s;if(*p=='-')++p;if(!*p)return fallback;
    for(;*p;p++)if(*p<'0'||*p>'9')return fallback;
    errno=0;char *end=NULL;long long v=strtoll(s,&end,10);
    return errno||!end||*end?fallback:(int64_t)v;
}
static uint64_t due_u64(const char *s,uint64_t fallback){
    if(!s||!*s)return fallback;
    for(const char *p=s;*p;p++)if(*p<'0'||*p>'9')return fallback;
    errno=0;char *end=NULL;unsigned long long v=strtoull(s,&end,10);
    return errno||!end||*end?fallback:(uint64_t)v;
}
#define DUE_NUMBER(key) "CASE WHEN jsonb_typeof(value_json->'" key "')='number' AND octet_length(value_json->>'" key "')<=20 THEN value_json->>'" key "' END"
#define DUE_TIMESTAMP(key) "CASE WHEN jsonb_typeof(value_json->'" key "')='string' AND octet_length(value_json->>'" key "')<=64 THEN value_json->>'" key "' END"
#define DUE_LONG(key) "COALESCE(jsonb_typeof(value_json->'" key "')='string' AND octet_length(value_json->>'" key "')>64,false)"

/* Claim only when due, under the same row lock as the manual and Rust paths.
 * A skip never creates the settings row, changes its version, or reads
 * credentials. Return an owned settings snapshot only for a successful claim. */
static bool acquire_due_scan_lease(vr_db_pool *database, const char *owner,
                                   int64_t ttl, char **snapshot, vr_error *error) {
    const char *params[] = {VR_YOUTUBE_HOME_SETTINGS_KEY, owner, NULL, NULL};
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    char *settings = NULL;
    char started[40], expires[40];
    bool ok = false, enabled = false, has_owner = false;
    due_time now, timestamp;
    *snapshot = NULL;
    if (!vr_db_transaction_begin(database, &tx, error) || !due_timeout(tx, error) ||
        !tx_query(tx, "SELECT COALESCE(value_json->'home_scan_enabled'='true'::jsonb,false),"
            "COALESCE(jsonb_typeof(value_json->'home_scan_lock_owner')='string' AND"
            " value_json->>'home_scan_lock_owner'<>'',false),"
            DUE_TIMESTAMP("home_scan_lock_until") "," DUE_NUMBER("home_scan_interval_minutes") ","
            DUE_TIMESTAMP("home_scan_last_finished_at") "," DUE_TIMESTAMP("home_scan_last_started_at")
            " FROM app_settings WHERE key=$1 FOR UPDATE", 1, params, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) goto skip;
    if (!due_bool(row, 0U, &enabled) || !due_bool(row, 1U, &has_owner)) goto done;
    if (!enabled) goto skip;
    if (!due_clock(&now)) goto done;
    if (has_owner && due_parse(vr_db_result_value(row, 0U, 2U, NULL), &timestamp) &&
        due_cmp(now, timestamp) < 0) goto skip;
    /* Match Rust: prefer a valid finish over a valid start; ignore invalid history. */
    if (due_parse(vr_db_result_value(row, 0U, 4U, NULL), &timestamp) ||
        due_parse(vr_db_result_value(row, 0U, 5U, NULL), &timestamp)) {
        int64_t minutes = due_i64(vr_db_result_value(row, 0U, 3U, NULL), 60);
        minutes = minutes < 1 ? 1 : minutes > 1440 ? 1440 : minutes;
        timestamp.sec += minutes * 60;
        if (due_cmp(now, timestamp) < 0) goto skip;
    }
    if (now.sec > INT64_MAX - ttl || !due_text(now, started) ||
        !due_text((due_time){now.sec + ttl, now.nano}, expires)) goto done;
    vr_db_result_free(row);
    row = NULL;
    params[2] = started;
    params[3] = expires;
    if (!tx_query(tx, "UPDATE app_settings SET value_json=value_json||jsonb_build_object("
            "'home_scan_lock_owner',$2::text,'home_scan_last_started_at',$3::text,"
            "'home_scan_lock_until',$4::text),version=version+1,updated_at=now() WHERE key=$1 "
            "RETURNING value_json::text", 4, params, &row, error) ||
        vr_db_result_rows(row) != 1U ||
        !copy_column(row, 0U, 0U, &settings, error) || !settings) goto done;
    vr_db_result_free(row);
    row = NULL;
    ok = vr_db_transaction_commit(tx, error);
    tx = NULL;
    if (ok) {
        *snapshot = settings;
        settings = NULL;
    }
    goto done;
skip:
    ok = true;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    free(settings);
    if (!ok && (!error || error->code == VR_ERROR_NONE))
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to claim scheduled YouTube Home scan");
    return ok;
}

static bool due_owned_tx(vr_db_transaction *tx,const char *owner,bool *held,vr_error *e){
    *held=false;vr_db_result *r=NULL;
    bool ok=tx_query(tx,"SELECT COALESCE(value_json->'home_scan_lock_owner'=to_jsonb($2::text),false),"
        DUE_TIMESTAMP("home_scan_lock_until") " FROM app_settings WHERE key=$1 FOR UPDATE",
        2,(const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY,owner},&r,e);
    if(ok&&vr_db_result_rows(r)==1U){
        bool owner_match=false;due_time expiration,now;
        const char *until=vr_db_result_value(r,0U,1U,NULL);
        ok=due_bool(r,0U,&owner_match)&&due_clock(&now);
        if(ok&&owner_match&&due_parse(until,&expiration)&&due_cmp(expiration,now)>0)*held=true;
    }
    vr_db_result_free(r);return ok;
}
static bool due_check(vr_youtube_home_due *d,vr_error *e){
    vr_db_transaction *tx=NULL;
    if(!vr_db_transaction_begin(d->database,&tx,e))return false;
    bool held=false,ok=due_timeout(tx,e)&&due_owned_tx(tx,d->owner,&held,e);
    vr_db_transaction_rollback(tx);
    if(ok&&!held)vr_error_set(e,VR_ERROR_CONFLICT,"YouTube home scan lease lost; refusing new workflows");
    return ok&&held;
}
static vr_youtube_home_due_result home_claim_impl(vr_db_pool *database,const vr_youtube_home_due_gate *gate,
    bool force,int64_t configured_ttl,const atomic_bool *cancel,vr_youtube_home_due **out,vr_youtube_home_due_options *options,vr_error *e){
    if(options)*options=(vr_youtube_home_due_options){0};
    if(!out||*out||!options||!e||!due_gate(gate)||!due_active(cancel))return VR_HOME_DUE_HELD;
    vr_error_clear(e);
    if(!database){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"missing Home due database");return VR_HOME_DUE_ERROR;}
    if(!force){
        bool paused=false;
        if(!vr_download_queue_paused(database,&paused,e))return VR_HOME_DUE_ERROR;
        if(paused)return VR_HOME_DUE_SKIPPED;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_youtube_home_due *d=NULL;
    vr_youtube_home_due_result status=VR_HOME_DUE_ERROR;unsigned long changed=0;
    char start[40],until[40],uuid[37],compact[33]={0};
    if(!vr_db_transaction_begin(database,&tx,e)||!due_timeout(tx,e))goto done;
    if(force){
        /* Original run_inner(force=true) inserts a missing settings row
         * inside the same transaction, before taking its row lock. */
        if(!tx_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,'{}'::jsonb,1) ON CONFLICT(key) DO NOTHING",
            1,(const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY},&r,e))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!tx_query(tx,
        "SELECT COALESCE(value_json->'home_scan_enabled'='true'::jsonb,false),"
        DUE_NUMBER("home_scan_interval_minutes") ","
        "COALESCE(jsonb_typeof(value_json->'home_scan_lock_owner')='string' AND value_json->>'home_scan_lock_owner'<>'',false),"
        DUE_TIMESTAMP("home_scan_lock_until") "," DUE_TIMESTAMP("home_scan_last_finished_at") "," DUE_TIMESTAMP("home_scan_last_started_at") ","
        DUE_NUMBER("home_scan_limit") ",COALESCE(value_json->'home_scan_long_videos_only'='true'::jsonb,false),"
        DUE_NUMBER("home_scan_min_duration_seconds") ","
        DUE_LONG("home_scan_lock_until") " OR " DUE_LONG("home_scan_last_finished_at") " OR " DUE_LONG("home_scan_last_started_at") ","
        DUE_LONG("home_scan_lock_until")
        " FROM app_settings WHERE key=$1 FOR UPDATE",1,(const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY},&r,e))goto done;
    if(vr_db_result_rows(r)==0U){status=VR_HOME_DUE_SKIPPED;goto done;}
    if(vr_db_result_rows(r)!=1U)goto done;
    bool enabled=false,owner=false,long_only=false,long_timestamp=false,long_lock=false;
    if(!due_bool(r,0U,&enabled)||!due_bool(r,2U,&owner)||!due_bool(r,7U,&long_only)||
       !due_bool(r,9U,&long_timestamp)||!due_bool(r,10U,&long_lock))goto done;
    if(!force&&!enabled){status=VR_HOME_DUE_SKIPPED;goto done;}
    if((!force&&long_timestamp)||(force&&owner&&long_lock)){status=VR_HOME_DUE_HELD;goto done;}
    const char *lock_until=vr_db_result_value(r,0U,3U,NULL),*finished=vr_db_result_value(r,0U,4U,NULL),*started=vr_db_result_value(r,0U,5U,NULL);
    due_time now,baseline,expiration;
    if(!due_clock(&now))goto done;
    if(owner&&lock_until){
        if(!due_parse(lock_until,&expiration)){status=VR_HOME_DUE_HELD;goto done;}
        if(due_cmp(expiration,now)>0){
            status=force?VR_HOME_DUE_CONFLICT:VR_HOME_DUE_SKIPPED;
            if(force)vr_error_set(e,VR_ERROR_CONFLICT,"conflict: YOUTUBE_HOME_SCAN_ALREADY_RUNNING: another home scan is active");
            goto done;
        }
    }
    if(!force){
        const char *chosen=finished?finished:started;
        int64_t interval=due_i64(vr_db_result_value(r,0U,1U,NULL),60);
        if(interval<1)interval=1;
        if(interval>1440)interval=1440;
        if(chosen){
            if(!due_parse(chosen,&baseline)){status=VR_HOME_DUE_HELD;goto done;}
            baseline.sec+=interval*60;
            if(due_cmp(now,baseline)<0){status=VR_HOME_DUE_SKIPPED;goto done;}
        }
    }
    uint64_t limit=due_u64(vr_db_result_value(r,0U,6U,NULL),10);
    if(limit<1U)limit=1U;
    if(limit>100U)limit=100U;
    uint64_t minimum=due_u64(vr_db_result_value(r,0U,8U,NULL),180);
    if(minimum>86400U)minimum=86400U;
    vr_db_result_free(r);r=NULL;
    d=calloc(1,sizeof(*d));if(!d)goto done;
    d->database=database;d->ttl=configured_ttl<30?30:configured_ttl>3600?3600:configured_ttl;
    d->options=(vr_youtube_home_due_options){(size_t)limit,long_only,minimum};
    if(now.sec>INT64_MAX-d->ttl||!due_text(now,start)||!due_text((due_time){now.sec+d->ttl,now.nano},until)||!random_uuid(uuid,compact,e))goto done;
    int n=snprintf(d->owner,sizeof(d->owner),force?"youtube-router:c-force:%ld:%s":"youtube-router:c-due:%ld:%s",(long)getpid(),compact);
    if(n<1||(size_t)n>=sizeof(d->owner))goto done;
    if(!due_active(cancel)){status=VR_HOME_DUE_HELD;goto done;}
    /* Original force acquire object(old) defaults nonobjects to {}, so
     * JSONB array/scalar concatenation must never create an array lease. */
    static const char force_update[]="UPDATE app_settings SET value_json="
        "(CASE WHEN jsonb_typeof(value_json)='object' THEN value_json ELSE '{}'::jsonb END)||jsonb_build_object("
        "'home_scan_lock_owner',$2::text,'home_scan_lock_until',$3::text,'home_scan_last_started_at',$4::text),"
        "version=version+1,updated_at=now() WHERE key=$1";
    static const char due_update[]="UPDATE app_settings SET value_json=value_json||jsonb_build_object("
        "'home_scan_lock_owner',$2::text,'home_scan_lock_until',$3::text,'home_scan_last_started_at',$4::text),"
        "version=version+1,updated_at=now() WHERE key=$1";
    if(!tx_query(tx,force?force_update:due_update,4,
        (const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY,d->owner,until,start},&r,e)||
        !affected(r,&changed,e)||changed!=1UL)goto done;
    if(!due_active(cancel)){status=VR_HOME_DUE_HELD;goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}
    tx=NULL;*out=d;*options=d->options;d=NULL;status=VR_HOME_DUE_CLAIMED;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    vr_crypto_clear(compact,sizeof(compact));vr_youtube_home_due_free(d);
    if(status==VR_HOME_DUE_ERROR&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"YouTube Home due acquisition failed");
    if(status==VR_HOME_DUE_SKIPPED||status==VR_HOME_DUE_CLAIMED)vr_error_clear(e);
    else if(status==VR_HOME_DUE_HELD)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube Home due state outside qualified bounds");
    return status;
}
vr_youtube_home_due_result vr_youtube_home_due_claim(vr_db_pool *database,const vr_youtube_home_due_gate *gate,
    int64_t configured_ttl,const atomic_bool *cancel,vr_youtube_home_due **out,vr_youtube_home_due_options *options,vr_error *e){
    return home_claim_impl(database,gate,false,configured_ttl,cancel,out,options,e);
}
vr_youtube_home_due_result vr_youtube_home_force_claim(vr_db_pool *database,const vr_youtube_home_due_gate *gate,
    bool trusted_manual_fixture,int64_t configured_ttl,const atomic_bool *cancel,
    vr_youtube_home_due **out,vr_youtube_home_due_options *options,vr_error *e){
#if defined(VR_YOUTUBE_HOME_RUN_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_RUN_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY == 1
    if(trusted_manual_fixture)return home_claim_impl(database,gate,true,configured_ttl,cancel,out,options,e);
#else
    (void)database;(void)gate;(void)trusted_manual_fixture;(void)configured_ttl;(void)cancel;(void)out;(void)options;
#endif
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic Home manual force gate held");return VR_HOME_DUE_HELD;
}
#undef DUE_LONG
#undef DUE_TIMESTAMP
#undef DUE_NUMBER

bool vr_youtube_home_due_view(const vr_youtube_home_due *d,vr_youtube_home_due_options *out){
    if(!out)return false;
    *out=(vr_youtube_home_due_options){0};
    if(!due_runtime_enabled()||!d||d->consumed)return false;
    *out=d->options;return true;
}
bool vr_youtube_home_due_renew(vr_youtube_home_due *d,const atomic_bool *cancel,vr_error *e){
    if(!due_runtime_enabled()||!d||d->consumed||!e||!due_active(cancel))return false;
    vr_error_clear(e);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,held=false;
    due_time now;char until[40];unsigned long changed=0;
    if(!vr_db_transaction_begin(d->database,&tx,e)||!due_timeout(tx,e)||!due_owned_tx(tx,d->owner,&held,e))goto done;
    if(!held){vr_error_set(e,VR_ERROR_CONFLICT,"YouTube home scan lease lost; refusing new workflows");goto done;}
    if(!due_clock(&now)||now.sec>INT64_MAX-d->ttl||!due_text((due_time){now.sec+d->ttl,now.nano},until)||!due_active(cancel))goto done;
    if(!tx_query(tx,"UPDATE app_settings SET value_json=value_json||jsonb_build_object('home_scan_lock_until',$2::text),"
        "version=version+1,updated_at=now() WHERE key=$1",2,
        (const char *const[]){VR_YOUTUBE_HOME_SETTINGS_KEY,until},&r,e)||!affected(r,&changed,e)||changed!=1UL||!due_active(cancel))goto done;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}
    tx=NULL;ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"YouTube Home renewal failed");
    return ok;
}
static bool due_feed_valid(const vr_youtube_home_due *d,const vr_youtube_home_feed *f){
    if(!f||f->video_count>d->options.limit||(f->video_count&&!f->videos)||f->stats.log_line_count>40U||
       (f->stats.log_line_count&&!f->stats.log_lines)||f->stats.min_duration_seconds!=d->options.min_duration_seconds)return false;
    const size_t counts[]={f->stats.candidate_count,f->stats.explicit_shorts_count,f->stats.known_duration_count,
        f->stats.unknown_duration_count,f->stats.below_min_duration_count,f->stats.kept_unknown_duration_count,f->stats.eligible_count};
    for(size_t i=0;i<sizeof(counts)/sizeof(counts[0]);i++)if(counts[i]>100000U)return false;
    if(f->video_count>f->stats.eligible_count)return false;
    for(size_t i=0;i<f->video_count;i++){
        const char *id=f->videos[i].id;
        if(id[11]!=0)return false;
        for(size_t j=0;j<11U;j++){
            unsigned char c=(unsigned char)id[j];
            if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
        }
        for(size_t j=0;j<i;j++)if(!strcmp(id,f->videos[j].id))return false;
        if(d->options.long_only&&(f->videos[i].is_short||
           (f->videos[i].has_duration&&f->videos[i].duration_seconds<d->options.min_duration_seconds)))return false;
    }
    for(size_t i=0;i<f->stats.log_line_count;i++){
        const char *s=f->stats.log_lines[i];if(!s||strnlen(s,4097U)>4096U)return false;
        for(size_t j=0;s[j];j++)if((unsigned char)s[j]<0x20U||(unsigned char)s[j]>0x7eU)return false;
    }
    return true;
}
static const char *due_failure(vr_youtube_home_due_failure failure){
    switch(failure){
    case VR_HOME_DUE_INPUT_ERROR:return "YouTube Home scan input or Cookie configuration rejected";
    case VR_HOME_DUE_LEASE_LOST:return "YouTube Home scan lost exclusive lease";
    default:return "YouTube Home scan failed";
    }
}
bool vr_youtube_home_due_fail(vr_youtube_home_due *d,vr_youtube_home_due_failure failure,vr_error *e){
    if(!due_runtime_enabled()||!d||d->consumed||!e||(unsigned)failure>(unsigned)VR_HOME_DUE_EXECUTION_ERROR)return false;
    vr_error_clear(e);d->consumed=true;
    /* Original finish(None, failure) resets every history metric/log. */
    vr_home_ingest_result empty={0};
    return finish_scan(d->database,d->owner,NULL,&empty,due_failure(failure),true,e);
}
bool vr_youtube_home_due_consume(vr_youtube_home_due *d,const vr_youtube_home_feed *feed,
    const atomic_bool *cancel,char **json,size_t *length,vr_error *e){
    if(json)*json=NULL;
    if(length)*length=0U;
    if(!due_runtime_enabled()||!d||d->consumed||!json||!length||!e)return false;
    vr_error_clear(e);d->consumed=true;
    vr_home_ingest_result rows={0};bool succeeded=false;
    if(!due_feed_valid(d,feed)||!due_active(cancel)){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"synthetic Home feed is not qualified");goto done;}
    if(!due_check(d,e))goto done;
    rows.created_task_ids=calloc(feed->video_count?feed->video_count:1U,sizeof(*rows.created_task_ids));
    rows.workflow_ids=calloc(feed->video_count?feed->video_count:1U,sizeof(*rows.workflow_ids));
    if(!rows.created_task_ids||!rows.workflow_ids){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"Home scan allocation failed");goto done;}
    for(size_t i=0;i<feed->video_count;i++){
        if(!due_active(cancel)||!due_check(d,e))goto done;
        bool duplicate=false,started=false,lost=false;char task[37],workflow[37];vr_error item={0};
        if(!create_home_task(d->database,feed->videos[i].id,&duplicate,task,workflow,&started,d->owner,&lost,&item)){
            if(lost){*e=item;goto done;}
            ++rows.failed_count;continue;
        }
        if(duplicate){++rows.skipped_duplicates;continue;}
        if(!started||!append_id(rows.created_task_ids,feed->video_count,&rows.created_task_count,task,e)||
           !append_id(rows.workflow_ids,feed->video_count,&rows.workflow_count,workflow,e))goto done;
    }
    if(!due_active(cancel)||!due_check(d,e)||!build_response(feed,&rows,json,length,e))goto done;
    succeeded=true;
done:
    {
        vr_error original=*e,finish_error={0};
        vr_home_ingest_result empty={0};
        const char *failure=original.code==VR_ERROR_CONFLICT?due_failure(VR_HOME_DUE_LEASE_LOST):
            original.code==VR_ERROR_INVALID_ARGUMENT?due_failure(VR_HOME_DUE_INPUT_ERROR):due_failure(VR_HOME_DUE_EXECUTION_ERROR);
        if(!finish_scan(d->database,d->owner,succeeded?feed:NULL,succeeded?&rows:&empty,succeeded?NULL:failure,true,&finish_error)){
            succeeded=false;*e=finish_error;
        }else if(!succeeded){*e=original;if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"YouTube Home scan failed");}
    }
    if(!succeeded){free(*json);*json=NULL;*length=0U;}else vr_error_clear(e);
    clear_ingest_result(&rows);return succeeded;
}
void vr_youtube_home_due_free(vr_youtube_home_due *d){if(d){vr_crypto_clear(d,sizeof(*d));free(d);}}
