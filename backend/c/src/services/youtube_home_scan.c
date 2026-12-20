#define _GNU_SOURCE

#include "videoroll/youtube_home_scan.h"

#include "videoroll/crypto.h"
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

static bool finish_scan(vr_db_pool *database, const char *owner,
                        const vr_youtube_home_feed *feed,
                        const vr_home_ingest_result *ingested,
                        const char *failure, vr_error *error) {
    static const char select_sql[] =
        "SELECT COALESCE(value_json->>'home_scan_lock_owner','') FROM app_settings "
        "WHERE key=$1 FOR UPDATE";
    static const char update_sql[] =
        "UPDATE app_settings SET value_json=((value_json-'home_scan_lock_owner'"
        "-'home_scan_lock_until')-CASE WHEN $3::boolean THEN 'home_scan_last_error' ELSE '' END)"
        "||jsonb_build_object('home_scan_last_finished_at',"
        "to_char(timezone('UTC',clock_timestamp()),'YYYY-MM-DD\"T\"HH24:MI:SS.US')||'Z')"
        "||$2::jsonb,version=version+1,updated_at=now() WHERE key=$1 "
        "AND value_json->>'home_scan_lock_owner'=$4";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    vr_json_document *patch = NULL;
    char *patch_json = NULL;
    size_t patch_length = 0U;
    size_t index;
    const char *parameters[4];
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
    {
        const char *select_values[] = {VR_YOUTUBE_HOME_SETTINGS_KEY};
        if (!tx_query(transaction, select_sql, 1, select_values, &result, error)) goto done;
    }
    if (vr_db_result_rows(result) != 1U || !copy_column(result, 0U, 0U, &current_owner, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (current_owner == NULL || strcmp(current_owner, owner) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube Home scan lease lost before finish");
        goto done;
    }
    parameters[0] = VR_YOUTUBE_HOME_SETTINGS_KEY;
    parameters[1] = patch_json;
    parameters[2] = clear_error ? "true" : "false";
    parameters[3] = owner;
    if (!tx_query(transaction, update_sql, 4, parameters, &result, error) ||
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

static bool create_home_task(vr_db_pool *database, const char *video_id,
                             bool *duplicate, char task_id[37],
                             char workflow_id[37], bool *workflow_started,
                             vr_error *error) {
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
    values[0] = advisory_key;
    if (!tx_query(transaction, advisory_sql, 1, values, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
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
    if (!tx_query(transaction, task_sql, 4, values, &result, error)) goto done;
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
        *duplicate = true;
        succeeded = true;
        goto done;
    }
    values[0] = task_uuid;
    if (!tx_query(transaction, owner_sql, 1, values, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!tx_query(transaction, savepoint_sql, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!random_uuid(workflow_uuid, workflow_compact, error) ||
        !random_uuid(insert_uuid, insert_compact, error)) goto done;
    {
        static const char configuration[] =
            "{\"origin\":\"youtube_home_scan\",\"legacy_auto_runtime_profile\":true}";
        values[0] = workflow_uuid;
        values[1] = task_uuid;
        values[2] = configuration;
        if (!tx_query(transaction, workflow_sql, 3, values, &result, error)) {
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
        if (!tx_query(transaction, inbox_sql, 4, values, &result, error)) {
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
        if (!tx_query(transaction, event_sql, 3, values, &result, error)) {
            enqueue_failed = true;
        } else {
            vr_db_result_free(result);
            result = NULL;
        }
    }
    if (enqueue_failed) {
        vr_error enqueue_error = *error;
        if (!tx_query(transaction, rollback_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
        if (!tx_query(transaction, release_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
        *error = enqueue_error;
    } else {
        if (!tx_query(transaction, release_savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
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

bool vr_youtube_home_scan_run_json(vr_db_pool *database, const vr_config *config,
                                   char **json, size_t *json_length,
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
    memset(&feed, 0, sizeof(feed));
    memset(&ingested, 0, sizeof(ingested));
    memset(&lease, 0, sizeof(lease));
    if (database == NULL || config == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube Home scan requires database configuration");
        return false;
    }
    if (!random_uuid(owner_uuid, owner_compact, error)) goto done;
    (void)snprintf(owner, sizeof(owner), "youtube-router:c:%ld:%s",
                   (long)getpid(), owner_compact);
    if (!acquire_scan_lease(database, owner, lock_ttl(), &snapshot, error)) goto done;
    acquired = true;
    if (!start_heartbeat(&lease, database, owner, lock_ttl(), error)) goto execute_done;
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
        if (!create_home_task(database, feed.videos[index].id, &duplicate,
                              task_id, workflow_id, &workflow_started, &item_error)) {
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
        if (!finish_scan(database, owner, feed_loaded ? &feed : NULL,
                         &ingested, finish_error, error)) {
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
    return succeeded;
}
