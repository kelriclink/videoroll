#define _POSIX_C_SOURCE 200809L

#include "videoroll/download_runtime.h"
#include "download_local.h"
#include "queue_limits.h"
#include "download_queue.h"
#include "videoroll/json.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define VR_DOWNLOAD_LINE_LIMIT 8192U
#define VR_DOWNLOAD_FORMAT_LIMIT 128U

typedef struct {
    char *key;
    bool selected;
    bool size_known;
    int64_t size;
    bool completed;
    int64_t completed_size;
} format_progress;

struct vr_download_progress_reporter {
    format_progress formats[VR_DOWNLOAD_FORMAT_LIMIT];
    size_t format_count;
    size_t selected_count;
    int16_t last_percent;
};

static bool uuid_text(const char *value) {
    if (value == NULL || strlen(value) != 36U) return false;
    for (size_t index = 0U; index < 36U; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (value[index] != '-') return false;
        } else if (strchr("0123456789abcdefABCDEF", value[index]) == NULL) {
            return false;
        }
    }
    return true;
}

static bool parse_nonnegative_integer(const char *value, int64_t *number) {
    char *end = NULL;
    long long parsed;
    if (value == NULL || number == NULL || value[0] == '\0') return false;
    errno = 0;
    parsed = strtoll(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed < 0) return false;
    *number = (int64_t)parsed;
    return true;
}

static bool parse_nonnegative_double(const char *value, double *number) {
    char *end = NULL;
    double parsed;
    if (value == NULL || number == NULL || value[0] == '\0') return false;
    errno = 0;
    parsed = strtod(value, &end);
    if (errno != 0 || end == value || *end != '\0' || !isfinite(parsed) || parsed < 0.0)
        return false;
    *number = parsed;
    return true;
}

static char *trim_ascii(char *text) {
    while (*text != '\0' && isspace((unsigned char)*text) != 0) ++text;
    size_t length = strlen(text);
    while (length > 0U && isspace((unsigned char)text[length - 1U]) != 0)
        text[--length] = '\0';
    return text;
}

static void set_progress(vr_download_progress *progress, int64_t bytes,
                         bool has_total, int64_t total, bool has_speed,
                         double speed, bool has_eta, int32_t eta, int16_t percent) {
    progress->downloaded_bytes = bytes;
    progress->has_total_bytes = has_total;
    progress->total_bytes = has_total ? total : 0;
    progress->has_speed_bytes_per_second = has_speed;
    progress->speed_bytes_per_second = has_speed ? speed : 0.0;
    progress->has_eta_seconds = has_eta;
    progress->eta_seconds = has_eta ? eta : 0;
    progress->percent = percent;
}

static bool parse_legacy_progress(char *line, vr_download_progress *progress) {
    char *fields[6];
    char *cursor;
    size_t count = 0U;
    int64_t downloaded, total = 0, estimate = 0, eta = 0;
    double speed = 0.0, reported = 0.0;
    bool has_total, has_speed, has_eta, has_percent;

    if (strncmp(line, "[download] ", 11U) == 0) line += 11U;
    if (strncmp(line, "vr2|", 4U) != 0) return false;
    cursor = line + 4U;
    fields[count++] = cursor;
    while (*cursor != '\0' && count < 6U) {
        if (*cursor == '|') {
            *cursor = '\0';
            fields[count++] = cursor + 1U;
        }
        ++cursor;
    }
    for (size_t index = 0U; index < count; ++index) fields[index] = trim_ascii(fields[index]);
    if (count != 6U || strchr(fields[5], '|') != NULL ||
        !parse_nonnegative_integer(fields[0], &downloaded)) return false;
    has_total = parse_nonnegative_integer(fields[1], &total);
    if (!has_total && parse_nonnegative_integer(fields[2], &estimate)) {
        total = estimate;
        has_total = true;
    }
    has_speed = parse_nonnegative_double(fields[3], &speed);
    has_eta = parse_nonnegative_integer(fields[4], &eta) && eta <= INT32_MAX;
    char *percent_text = fields[5];
    size_t percent_length = strlen(percent_text);
    if (percent_length > 0U && percent_text[percent_length - 1U] == '%')
        percent_text[percent_length - 1U] = '\0';
    has_percent = parse_nonnegative_double(percent_text, &reported) && reported <= 100.0;
    double computed = has_total && total > 0
        ? fmin((double)downloaded * 100.0 / (double)total, 99.0) : 0.0;
    double value = has_percent ? reported : computed;
    int16_t percent = (int16_t)floor(fmin(fmax(value, 0.0), 99.0));
    set_progress(progress, downloaded, has_total, total, has_speed, speed,
                 has_eta, (int32_t)eta, percent);
    return true;
}

static bool json_nonnegative_integer(const vr_json_document *document,
                                     vr_json_value value, int64_t *number) {
    double parsed;
    if (vr_json_value_is_null(document, value)) return false;
    if (vr_json_value_number(document, value, &parsed)) {
        if (!isfinite(parsed) || parsed < 0.0) return false;
        *number = parsed >= (double)INT64_MAX ? INT64_MAX : (int64_t)parsed;
        return true;
    }
    const char *text;
    size_t length;
    if (!vr_json_value_is_string(document, value, &text, &length) || length == 0U ||
        length >= 64U) return false;
    char buffer[64];
    memcpy(buffer, text, length);
    buffer[length] = '\0';
    return parse_nonnegative_double(buffer, &parsed) &&
        ((*number = parsed >= (double)INT64_MAX ? INT64_MAX : (int64_t)parsed), true);
}

static bool json_positive_integer(const vr_json_document *document,
                                  vr_json_value value, int64_t *number) {
    return json_nonnegative_integer(document, value, number) && *number > 0;
}

static bool json_nonnegative_number(const vr_json_document *document,
                                    vr_json_value value, double *number) {
    return vr_json_value_number(document, value, number) &&
        isfinite(*number) && ((*number = fmax(*number, 0.0)), true);
}

static int64_t saturating_add(int64_t left, int64_t right) {
    return right > INT64_MAX - left ? INT64_MAX : left + right;
}

static format_progress *format_get(vr_download_progress_reporter *reporter,
                                   const char *key, size_t key_length) {
    for (size_t index = 0U; index < reporter->format_count; ++index) {
        format_progress *entry = &reporter->formats[index];
        if (strlen(entry->key) == key_length && memcmp(entry->key, key, key_length) == 0)
            return entry;
    }
    if (reporter->format_count >= VR_DOWNLOAD_FORMAT_LIMIT) return NULL;
    format_progress *entry = &reporter->formats[reporter->format_count];
    entry->key = malloc(key_length + 1U);
    if (entry->key == NULL) return NULL;
    memcpy(entry->key, key, key_length);
    entry->key[key_length] = '\0';
    entry->selected = false;
    entry->size_known = false;
    entry->size = 0;
    entry->completed = false;
    entry->completed_size = 0;
    ++reporter->format_count;
    return entry;
}

static void clear_selected(vr_download_progress_reporter *reporter) {
    reporter->selected_count = 0U;
    for (size_t index = 0U; index < reporter->format_count; ++index)
        reporter->formats[index].selected = false;
}

static void reporter_reset(vr_download_progress_reporter *reporter) {
    for (size_t index = 0U; index < reporter->format_count; ++index)
        free(reporter->formats[index].key);
    memset(reporter->formats, 0, sizeof(reporter->formats));
    reporter->format_count = 0U;
    reporter->selected_count = 0U;
    reporter->last_percent = 0;
}

static bool parse_total_line(vr_download_progress_reporter *reporter,
                             const char *line, size_t length) {
    const char *payload = line + 9U;
    size_t payload_length = length - 9U;
    const char *separator = memchr(payload, '\t', payload_length);
    size_t formats_length = separator == NULL ? payload_length : (size_t)(separator - payload);
    vr_json_document *formats_document = NULL;
    vr_error ignored;
    if (!vr_json_parse(payload, formats_length, VR_DOWNLOAD_LINE_LIMIT,
                       &formats_document, &ignored)) return true;

    double duration = 0.0;
    if (separator != NULL) {
        size_t duration_length = payload_length - formats_length - 1U;
        vr_json_document *duration_document = NULL;
        if (vr_json_parse(separator + 1U, duration_length, VR_DOWNLOAD_LINE_LIMIT,
                          &duration_document, &ignored)) {
            (void)vr_json_value_number(duration_document,
                vr_json_root_value(duration_document), &duration);
            if (!isfinite(duration) || duration <= 0.0) duration = 0.0;
            vr_json_document_free(duration_document);
        }
    }

    clear_selected(reporter);
    vr_json_value formats = vr_json_root_value(formats_document);
    size_t count = vr_json_value_size(formats_document, formats);
    for (size_t index = 0U; index < count && reporter->selected_count < VR_DOWNLOAD_FORMAT_LIMIT;
         ++index) {
        vr_json_value item = vr_json_array_get_value(formats_document, formats, index);
        const char *id;
        size_t id_length;
        if (!vr_json_value_is_object(formats_document, item) ||
            !vr_json_value_is_string(formats_document,
                vr_json_object_get_value(formats_document, item, "format_id"), &id, &id_length) ||
            id_length == 0U) continue;
        int64_t size = 0;
        bool known = json_positive_integer(formats_document,
            vr_json_object_get_value(formats_document, item, "filesize"), &size) ||
            json_positive_integer(formats_document,
            vr_json_object_get_value(formats_document, item, "filesize_approx"), &size);
        if (!known && duration > 0.0) {
            double bitrate;
            if (json_nonnegative_number(formats_document,
                    vr_json_object_get_value(formats_document, item, "tbr"), &bitrate) &&
                bitrate > 0.0) {
                double estimated = bitrate * 125.0 * duration;
                if (isfinite(estimated) && estimated > 0.0) {
                    size = estimated >= (double)INT64_MAX ? INT64_MAX : (int64_t)estimated;
                    known = true;
                }
            }
        }
        format_progress *entry = format_get(reporter, id, id_length);
        if (entry == NULL) {
            vr_json_document_free(formats_document);
            return false;
        }
        if (!entry->selected) ++reporter->selected_count;
        entry->selected = true;
        entry->size_known = known;
        entry->size = known ? size : 0;
    }
    vr_json_document_free(formats_document);
    return true;
}

static int64_t requested_total(const vr_json_document *document, vr_json_value requested) {
    int64_t total = 0;
    size_t count = vr_json_value_size(document, requested);
    for (size_t index = 0U; index < count; ++index) {
        vr_json_value item = vr_json_array_get_value(document, requested, index);
        if (!vr_json_value_is_object(document, item)) continue;
        int64_t size;
        if (json_positive_integer(document, vr_json_object_get_value(document, item, "filesize"), &size) ||
            json_positive_integer(document, vr_json_object_get_value(document, item, "filesize_approx"), &size))
            total = saturating_add(total, size);
    }
    return total;
}

static bool split_protocol_fields(const char *payload, size_t payload_length,
                                  const char **fields, size_t *lengths, size_t expected) {
    size_t count = 0U;
    size_t start = 0U;
    for (size_t index = 0U; index <= payload_length; ++index) {
        if (index == payload_length || payload[index] == '\t') {
            if (count >= expected) return false;
            fields[count] = payload + start;
            lengths[count] = index - start;
            ++count;
            start = index + 1U;
        }
    }
    return count == expected;
}

static bool parse_json_slice(const char *text, size_t length,
                             vr_json_document **document) {
    vr_error ignored;
    return vr_json_parse(text, length, VR_DOWNLOAD_LINE_LIMIT, document, &ignored);
}

static bool current_protocol_line(vr_download_progress_reporter *reporter,
                                  const char *line, size_t length,
                                  vr_download_progress *progress,
                                  bool *has_progress, bool *finished) {
    const char *fields[3];
    size_t lengths[3];
    if (length < 5U || memcmp(line, "vr2p\t", 5U) != 0 ||
        !split_protocol_fields(line + 5U, length - 5U, fields, lengths, 3U)) return true;

    vr_json_document *event_doc = NULL;
    vr_json_document *format_doc = NULL;
    vr_json_document *requested_doc = NULL;
    if (!parse_json_slice(fields[0], lengths[0], &event_doc)) return true;
    if (!parse_json_slice(fields[1], lengths[1], &format_doc) &&
        !parse_json_slice("null", 4U, &format_doc)) {
        vr_json_document_free(event_doc);
        return true;
    }
    if (!parse_json_slice(fields[2], lengths[2], &requested_doc) &&
        !parse_json_slice("null", 4U, &requested_doc)) {
        vr_json_document_free(event_doc);
        vr_json_document_free(format_doc);
        return true;
    }
    vr_json_value event = vr_json_root_value(event_doc);
    const char *status;
    size_t status_length;
    if (!vr_json_value_is_string(event_doc,
            vr_json_object_get_value(event_doc, event, "status"), &status, &status_length))
        goto done;
    if (status_length == 8U && memcmp(status, "retrying", 8U) == 0) {
        reporter_reset(reporter);
        set_progress(progress, 0, false, 0, false, 0.0, false, 0, 0);
        *has_progress = true;
        *finished = true;
        goto done;
    }
    bool is_finished = status_length == 8U && memcmp(status, "finished", 8U) == 0;
    if (!is_finished && !(status_length == 11U && memcmp(status, "downloading", 11U) == 0))
        goto done;

    int64_t current = 0;
    bool has_current = json_positive_integer(event_doc,
        vr_json_object_get_value(event_doc, event, "total_bytes"), &current) ||
        json_positive_integer(event_doc,
        vr_json_object_get_value(event_doc, event, "total_bytes_estimate"), &current);
    int64_t downloaded = 0;
    bool has_downloaded = json_nonnegative_integer(event_doc,
        vr_json_object_get_value(event_doc, event, "downloaded_bytes"), &downloaded);
    if (!has_downloaded && is_finished && has_current) downloaded = current;

    const char *key = NULL;
    size_t key_length = 0U;
    if (!vr_json_value_is_null(format_doc, vr_json_root_value(format_doc)))
        (void)vr_json_value_is_string(format_doc, vr_json_root_value(format_doc), &key, &key_length);
    if (key == NULL || key_length == 0U)
        (void)vr_json_value_is_string(event_doc,
            vr_json_object_get_value(event_doc, event, "filename"), &key, &key_length);
    if (key == NULL || key_length == 0U)
        (void)vr_json_value_is_string(event_doc,
            vr_json_object_get_value(event_doc, event, "tmpfilename"), &key, &key_length);
    if (key == NULL || key_length == 0U) {
        key = "download";
        key_length = 8U;
    }
    format_progress *entry = format_get(reporter, key, key_length);
    if (entry == NULL) {
        vr_json_document_free(event_doc);
        vr_json_document_free(format_doc);
        vr_json_document_free(requested_doc);
        return false;
    }
    if (is_finished) {
        entry->completed = true;
        entry->completed_size = has_current ? current : downloaded;
    }

    int64_t aggregate = downloaded;
    for (size_t index = 0U; index < reporter->format_count; ++index) {
        format_progress *other = &reporter->formats[index];
        if (other != entry && other->completed) aggregate = saturating_add(aggregate, other->completed_size);
    }
    bool selected_split = reporter->selected_count > 1U && entry->selected;
    if (selected_split) {
        int64_t actual = has_current ? current : downloaded;
        bool has_actual = has_current || is_finished;
        if (has_actual) {
            entry->size = actual > downloaded ? actual : downloaded;
            entry->size_known = true;
        }
    }
    int64_t total = requested_total(requested_doc, vr_json_root_value(requested_doc));
    if (selected_split) {
        total = 0;
        bool all_sizes_known = true;
        for (size_t index = 0U; index < reporter->format_count; ++index) {
            format_progress *item = &reporter->formats[index];
            if (!item->selected) continue;
            if (!item->size_known) {
                all_sizes_known = false;
                break;
            }
            total = saturating_add(total, item->size);
        }
        if (!all_sizes_known) total = 0;
    }
    bool split = selected_split || total > 0;
    int64_t numerator = split ? aggregate : downloaded;
    bool has_total = selected_split ? total > 0 : total > 0 || has_current;
    int64_t effective_total = selected_split
        ? (total > numerator ? total : numerator)
        : (total > 0 ? total : current);
    bool all_finished = selected_split;
    if (selected_split) {
        for (size_t index = 0U; index < reporter->format_count; ++index)
            if (reporter->formats[index].selected && !reporter->formats[index].completed)
                all_finished = false;
    }
    double ratio = 0.0;
    if (has_total && effective_total > 0) {
        ratio = (double)numerator / (double)effective_total;
    } else if (selected_split && reporter->selected_count > 0U) {
        size_t completed_count = 0U;
        for (size_t index = 0U; index < reporter->format_count; ++index)
            if (reporter->formats[index].selected && &reporter->formats[index] != entry &&
                reporter->formats[index].completed) ++completed_count;
        double part = is_finished ? 1.0 : has_current && current > 0
            ? fmin((double)downloaded / (double)current, 1.0) : 0.0;
        ratio = ((double)completed_count + part) / (double)reporter->selected_count;
    }
    int16_t percent = (int16_t)floor(fmin(fmax(ratio, 0.0), 1.0) * 95.0);
    if (percent < reporter->last_percent) percent = reporter->last_percent;
    if (percent > 95) percent = 95;
    if (selected_split && !all_finished && percent > 94) percent = 94;
    if (all_finished || (is_finished && !selected_split && total == 0)) percent = 95;
    reporter->last_percent = percent;

    double speed = 0.0;
    bool has_speed = json_nonnegative_number(event_doc,
        vr_json_object_get_value(event_doc, event, "speed"), &speed);
    int64_t eta = 0;
    bool has_eta = json_nonnegative_integer(event_doc,
        vr_json_object_get_value(event_doc, event, "eta"), &eta) && eta <= INT32_MAX;
    set_progress(progress, numerator, has_total, effective_total, has_speed, speed,
                 has_eta, (int32_t)eta, percent);
    *has_progress = true;
    *finished = is_finished;

done:
    vr_json_document_free(event_doc);
    vr_json_document_free(format_doc);
    vr_json_document_free(requested_doc);
    return true;
}

bool vr_download_progress_reporter_create(vr_download_progress_reporter **reporter,
                                          vr_error *error) {
    if (reporter == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "progress reporter output is NULL");
        return false;
    }
    *reporter = calloc(1U, sizeof(**reporter));
    if (*reporter == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate download progress reporter");
        return false;
    }
    vr_error_clear(error);
    return true;
}

void vr_download_progress_reporter_free(vr_download_progress_reporter *reporter) {
    if (reporter == NULL) return;
    for (size_t index = 0U; index < reporter->format_count; ++index)
        free(reporter->formats[index].key);
    free(reporter);
}

bool vr_download_progress_reporter_feed(vr_download_progress_reporter *reporter,
                                        const char *line, size_t line_length,
                                        vr_download_progress *progress,
                                        bool *has_progress, bool *finished,
                                        vr_error *error) {
    if (reporter == NULL || line == NULL || progress == NULL ||
        has_progress == NULL || finished == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "download progress input is incomplete");
        return false;
    }
    *has_progress = false;
    *finished = false;
    if (line_length > VR_DOWNLOAD_LINE_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "yt-dlp progress line exceeds 8 KiB");
        return false;
    }
    if (line_length >= 11U && memcmp(line, "[download] ", 11U) == 0) {
        line += 11U;
        line_length -= 11U;
    }
    if (line_length >= 9U && memcmp(line, "vr2total\t", 9U) == 0) {
        if (!parse_total_line(reporter, line, line_length)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "too many selected download formats");
            return false;
        }
        vr_error_clear(error);
        return true;
    }
    if (line_length >= 5U && memcmp(line, "vr2p\t", 5U) == 0) {
        bool okay = current_protocol_line(reporter, line, line_length, progress,
                                          has_progress, finished);
        if (!okay) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "too many download progress formats");
            return false;
        }
        vr_error_clear(error);
        return true;
    }
    if (line_length > 0U && line_length <= VR_DOWNLOAD_LINE_LIMIT) {
        char buffer[VR_DOWNLOAD_LINE_LIMIT + 1U];
        /* Rust strings may contain NUL. Preserve its non-numeric/non-space
         * meaning for the legacy C tokenizer, never truncate at an untrusted
         * embedded NUL before inspecting the full bounded span. */
        for (size_t i=0U;i<line_length;++i) buffer[i]=line[i]=='\0'?'\x01':line[i];
        buffer[line_length] = '\0';
        if (parse_legacy_progress(buffer, progress)) {
            if (progress->percent > 95) progress->percent = 95;
            if (progress->percent < reporter->last_percent)
                progress->percent = reporter->last_percent;
            reporter->last_percent = progress->percent;
            *has_progress = true;
        }
    }
    vr_error_clear(error);
    return true;
}

bool vr_download_progress_record(vr_db_pool *database, const char *job_id,
                                 const char *lease_token,
                                 const vr_download_progress *progress,
                                 bool *recorded, vr_error *error) {
    static const char update_sql[] =
        "UPDATE tasks t SET download_stage_job_id=j.id,download_stage_bytes=$3::bigint,"
        "download_stage_total_bytes=$4::bigint,download_stage_speed=$5::double precision,"
        "download_stage_eta_seconds=$6::integer,download_stage_percent=$7::smallint,"
        "download_stage_updated_at=now() FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "WHERE t.id=j.task_id AND t.runtime_owner='rust' AND j.id=$1::uuid "
        "AND j.lease_token=$2::uuid AND j.lease_until>now() AND j.stage='download' "
        "AND j.state='running' AND w.state='running'";
    if (database == NULL || !uuid_text(job_id) || !uuid_text(lease_token) ||
        progress == NULL || recorded == NULL || progress->downloaded_bytes < 0 ||
        progress->percent < 0 || progress->percent > 99 ||
        (progress->has_total_bytes && progress->total_bytes < 0) ||
        (progress->has_speed_bytes_per_second &&
         (!isfinite(progress->speed_bytes_per_second) || progress->speed_bytes_per_second < 0.0)) ||
        (progress->has_eta_seconds && progress->eta_seconds < 0)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid download progress values");
        return false;
    }
    char bytes_text[32], total_text[32], speed_text[48], eta_text[24], percent_text[8];
    (void)snprintf(bytes_text, sizeof(bytes_text), "%lld", (long long)progress->downloaded_bytes);
    (void)snprintf(total_text, sizeof(total_text), "%lld", (long long)progress->total_bytes);
    (void)snprintf(speed_text, sizeof(speed_text), "%.17g", progress->speed_bytes_per_second);
    (void)snprintf(eta_text, sizeof(eta_text), "%d", progress->eta_seconds);
    (void)snprintf(percent_text, sizeof(percent_text), "%d", (int)progress->percent);
    const char *args[] = {job_id, lease_token, bytes_text,
        progress->has_total_bytes ? total_text : NULL,
        progress->has_speed_bytes_per_second ? speed_text : NULL,
        progress->has_eta_seconds ? eta_text : NULL, percent_text};
    vr_db_result *result = NULL;
    if (!vr_db_query_params(database, update_sql, 7, args, &result, error)) return false;
    unsigned long changed = 0UL;
    bool okay = vr_db_result_affected_rows(result, &changed);
    vr_db_result_free(result);
    if (!okay) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to inspect download progress update");
        return false;
    }
    *recorded = changed == 1UL;
    vr_error_clear(error);
    return true;
}

static bool parse_i64_text(const char *text, int64_t *value) {
    char *end = NULL;
    long long parsed;
    if (text == NULL || value == NULL || text[0] == '\0') return false;
    errno = 0;
    parsed = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    *value = (int64_t)parsed;
    return true;
}

static int64_t youtube_download_limit(vr_db_transaction *transaction,
                                      vr_error *error) {
    static const char sql[] =
        "SELECT value_json::text FROM app_settings"
        " WHERE key='workflow.youtube_download_concurrency'";
    vr_db_result *result = NULL;
    int64_t limit = 2;
    if (!vr_db_transaction_query(transaction, sql, 0, NULL, &result, error))
        return -1;
    if (vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "YouTube download concurrency setting lookup is invalid");
        return -1;
    }
    if (vr_db_result_rows(result) == 1U) {
        size_t length = 0;
        const char *text = vr_db_result_value(result, 0U, 0U, &length);
        vr_json_document *document = NULL;
        if (text == NULL || !vr_json_parse(text, length, 4U * 1024U * 1024U, &document, error)) {
            vr_db_result_free(result);
            return -1;
        }
        limit = vr_queue_download_limit(document);
        vr_json_document_free(document);
    }
    vr_db_result_free(result);
    return limit;
}

static bool runtime_identity(char *host, size_t host_capacity,
                             char *boot_id, size_t boot_capacity,
                             bool *has_boot_id, vr_error *error) {
    FILE *stream;
    size_t length;
    if (host == NULL || host_capacity < 2U || boot_id == NULL ||
        boot_capacity < 2U || has_boot_id == NULL ||
        gethostname(host, host_capacity) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "unable to read worker host identity");
        return false;
    }
    host[host_capacity - 1U] = '\0';
    *has_boot_id = false;
    stream = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (stream == NULL) return true;
    if (fgets(boot_id, (int)boot_capacity, stream) != NULL) {
        length = strlen(boot_id);
        while (length > 0U && (boot_id[length - 1U] == '\n' ||
                               boot_id[length - 1U] == '\r'))
            boot_id[--length] = '\0';
        *has_boot_id = length > 0U;
    }
    (void)fclose(stream);
    return true;
}

static bool download_claim_scoped(vr_db_pool *database, const char *task_id,
                              const char *workflow_id, unsigned int lease_seconds, const char *claim_kind,
                              bool unscoped, const char *const *raw_proof, vr_download_job_lease *lease, bool *claimed,
                              vr_local_raw *local, vr_download_queue_kind *kind,
                              vr_download_prepare_manual prepare, const void *context, vr_error *error) {
    static const char admission_lock_sql[] =
        "SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))";
    static const char pause_sql[] =
        "SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb"
        " FROM app_settings WHERE key='workflow.global_pause'),false)";
    static const char active_sql[] =
        "SELECT (SELECT count(*) FROM vr2_jobs j"
        " JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id"
        " WHERE t.runtime_owner='rust' AND t.status<>'canceled'::task_status"
        " AND w.current_stage=j.stage AND w.generation=j.generation"
        " AND j.stage='download' AND j.state='running'"
        " AND j.lease_until>now() AND w.state='running')"
        " + (SELECT count(*) FROM operation_inbox op"
        " WHERE op.operation_key LIKE 'youtube-download:%'"
        " AND op.status='processing' AND op.lease_until>now())";
    static const char claim_prefix[] =
        "WITH next AS ("
        " SELECT j.id,j.state AS prior_state,j.lease_until AS prior_lease_until"
        " ,a.id AS raw_id,a.storage_key AS raw_key,a.sha256 AS raw_sha,a.size_bytes AS raw_size"
        ",CASE WHEN w.configuration ? 'source_recovery' THEN 'recovery'"
        " WHEN w.configuration->'manual_download_only'='true'::jsonb THEN 'manual'"
        " ELSE 'ordinary' END AS queue_kind"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id"
        " LEFT JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes FROM assets"
        " WHERE $6::text='ordinary-local' AND task_id=t.id AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
        " WHERE ($1::uuid IS NULL OR (j.task_id=$1::uuid AND j.workflow_id=$2::uuid))"
        " AND j.stage='download' AND j.attempts<j.max_attempts"
        " AND w.state='running' AND w.current_stage=j.stage"
        " AND w.generation=j.generation AND t.runtime_owner='rust'"
        " AND t.status<>'canceled'::task_status"
        " AND (($6::text='recovery' AND jsonb_typeof(w.configuration->'source_recovery')='object'"
        " AND t.source_type::text='youtube' AND t.source_license::text<>'unknown'"
        " AND t.status::text NOT IN ('published','publishing') AND t.stopped_status IS NULL)"
        " OR ($6::text='manual' AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND NOT (w.configuration ? 'source_recovery'))"
        " OR ($6::text='manual-enqueued' AND t.source_type::text='youtube'"
        " AND t.source_url=$11::text AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND w.configuration->'manual_download_enqueued'='true'::jsonb"
        " AND NOT (w.configuration ? 'source_recovery')"
        " AND EXISTS(SELECT 1 FROM assets a WHERE a.id=$7::uuid AND a.task_id=t.id"
        " AND a.kind='video_raw'::asset_kind AND a.storage_key=$8 AND a.sha256=$9"
        " AND a.size_bytes=$10::bigint AND a.id=(SELECT id FROM assets WHERE task_id=t.id"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1))"
        " AND (SELECT count(*) FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind AND storage_key=$8)=1"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||t.id::text"
        " AND op.status IN ('pending','queued','processing','unknown')))";
    static const char claim_restricted[] =
        " OR ($6::text='manual-enqueued-transfer' AND t.source_type::text='youtube'"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND t.source_url=$11::text AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND w.configuration->'manual_download_enqueued'='true'::jsonb"
        " AND NOT (w.configuration ? 'source_recovery')"
        " AND (($7::uuid IS NULL AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind))"
        " OR EXISTS(SELECT 1 FROM assets a WHERE a.id=$7::uuid AND a.task_id=t.id"
        " AND a.kind='video_raw'::asset_kind AND a.storage_key=$8 AND a.sha256 IS NOT DISTINCT FROM $9::text"
        " AND a.size_bytes IS NOT DISTINCT FROM $10::bigint AND a.id=(SELECT id FROM assets WHERE task_id=t.id"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1)"
        " AND (SELECT count(*) FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind AND storage_key=$8)=1))"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||t.id::text"
        " AND op.status IN ('pending','queued','processing','unknown')))"
        " OR ($6::text='ordinary-local' AND " VR_LOCAL_DOWNLOAD_SCOPE ")"
        " OR ($6::text='resident' AND ";
    static const char claim_suffix[] =
        ")"
        " OR ($6::text='ordinary' AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false)"
        " AND NOT (w.configuration ? 'source_recovery')))"
        " AND ((j.state='pending' AND j.available_at<=now()) OR"
        "      (j.state='running' AND (j.lease_until IS NULL OR"
        "                              j.lease_until<=clock_timestamp())))"
        " ORDER BY CASE WHEN $6::text IN ('ordinary','ordinary-local','resident') THEN t.priority ELSE 0 END DESC,"
        " j.available_at + CASE WHEN $6::text IN ('ordinary','ordinary-local','resident') THEN"
        " LEAST(interval '5 minutes',GREATEST(interval '0 seconds',"
        " COALESCE(NULLIF(t.download_stage_total_bytes,0),268435456)::double precision / 4194304.0 * interval '1 second'))"
        " ELSE interval '0 seconds' END,j.created_at,j.id"
        " FOR UPDATE OF j SKIP LOCKED LIMIT 1),"
        " claimed AS (UPDATE vr2_jobs j SET state='running',"
        " lease_token=gen_random_uuid(),"
        " lease_until=clock_timestamp()+($3::bigint*interval '1 second'),"
        " attempts=j.attempts+1,started_at=COALESCE(j.started_at,now()),"
        " updated_at=now() FROM next WHERE j.id=next.id"
        " RETURNING j.id,j.workflow_id,j.task_id,j.lease_token,j.attempts,"
        " j.max_attempts,j.generation,next.prior_state,next.prior_lease_until,"
        " next.raw_id,next.raw_key,next.raw_sha,next.raw_size,next.queue_kind),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),c.workflow_id,c.id,'job.claimed',"
        " jsonb_build_object('stage','download','attempts',c.attempts,"
        " 'previous_state',c.prior_state,'previous_lease_until',c.prior_lease_until,"
        " 'lease_token',c.lease_token,'boot_id',$4::text,'host',$5::text)"
        " FROM claimed c RETURNING job_id)"
        " SELECT CASE WHEN"
        " (SELECT count(*) FROM event WHERE job_id=claimed.id)<>1 THEN NULL ELSE id::text END,"
        " workflow_id::text,task_id::text,lease_token::text,"
        " attempts::text,max_attempts::text,generation::text,raw_id::text,raw_key,raw_sha,raw_size::text,"
        " queue_kind FROM claimed";
    /* Keep the individual SQL literals within C17's portable size limit. */
    static const char resident_scope[] = VR_DOWNLOAD_RESIDENT_SCOPE;
    char claim_sql[sizeof(claim_prefix)+sizeof(claim_restricted)+sizeof(resident_scope)+sizeof(claim_suffix)-3U];
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char host[256];
    char boot_id[64];
    bool has_boot_id;
    bool allowed;
    int64_t active;
    char lease_seconds_text[16];
    char prepared_workflow_id[37] = {0};
    bool okay = false;

    if (claimed != NULL) *claimed = false;
    if (lease != NULL) memset(lease, 0, sizeof(*lease));
    if (database == NULL || (local && (!local->stop || kind)) ||
        (unscoped ? (task_id || workflow_id || strcmp(claim_kind,
                     local ? "ordinary-local" : kind ? "resident" : "ordinary") != 0)
                  : (!uuid_text(task_id) || (!prepare && !uuid_text(workflow_id)))) ||
        lease_seconds < 30U || lease_seconds > 3600U || lease == NULL ||
        claimed == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid download claim arguments");
        return false;
    }
    vr_error_clear(error);
    const char *backend = getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if ((unscoped || raw_proof) && backend && strcmp(backend,"index-echo")==0) return true;
    if (!runtime_identity(host, sizeof(host), boot_id, sizeof(boot_id),
                          &has_boot_id, error) ||
        !vr_db_transaction_begin(database, &transaction, error)) goto done;
    /* Take a fresh snapshot after winning the shared job fence even when
     * the pool defaults to repeatable read. Hidden leases are not vacancies. */
    if (!vr_db_transaction_query(transaction, "SET TRANSACTION ISOLATION LEVEL READ COMMITTED",
                                 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    if (!vr_db_transaction_query(transaction,
            "SELECT set_config('row_security','off',true),"
            " set_config('statement_timeout',LEAST(NULLIF(setting::int,0),5000)::text,true)"
            " FROM pg_settings WHERE name='statement_timeout'",
            0, NULL, &result, error) || vr_db_result_rows(result) != 1U) goto done;
    vr_db_result_free(result);
    if (!vr_db_transaction_query(transaction, admission_lock_sql, 0, NULL,
                                 &result, error)) goto done;
    const char *value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || (strcmp(value, "t") != 0 && strcmp(value, "f") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download admission lock is invalid");
        goto done;
    }
    allowed = strcmp(value, "t") == 0;
    vr_db_result_free(result);
    result = NULL;
    if (!allowed) {
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        okay = true;
        goto done;
    }
    /* A row lock alone misses the first pause or quota INSERT. Keep SHARE
     * through claim + event COMMIT only, never through provider work. Do
     * not queue behind a settings writer while holding the admission lock. */
    if (!vr_db_transaction_query(transaction, "LOCK TABLE app_settings IN SHARE MODE NOWAIT",
                                 0, NULL, &result, error)) {
        if (error->code != VR_ERROR_LOCK_BUSY) goto done;
        okay = vr_db_transaction_rollback_checked(transaction);
        transaction = NULL;
        if (okay) vr_error_clear(error);
        else vr_error_set(error, VR_ERROR_INTERNAL, "download admission rollback unconfirmed");
        goto done;
    }
    vr_db_result_free(result);
    if (!vr_db_transaction_query(transaction, pause_sql, 0, NULL, &result, error))
        goto done;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || (strcmp(value, "t") != 0 && strcmp(value, "f") != 0)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "workflow pause state is invalid");
        goto done;
    }
    allowed = strcmp(value, "t") != 0;
    vr_db_result_free(result);
    result = NULL;
    if (!allowed) {
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        okay = true;
        goto done;
    }
    int64_t limit = youtube_download_limit(transaction, error);
    if (limit < 1) goto done;
    if (!vr_db_transaction_query(transaction, active_sql, 0, NULL, &result, error))
        goto done;
    value = vr_db_result_value(result, 0U, 0U, NULL);
    if (value == NULL || !parse_i64_text(value, &active) || active < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "active download count is invalid");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (active >= limit) {
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        okay = true;
        goto done;
    }
    if (local && *local->stop) {
        okay=vr_db_transaction_rollback_checked(transaction);
        transaction=NULL;
        goto done;
    }
    /* Only create the direct manual workflow after winning admission. Keep
     * its writes private until the matching lease and claim event commit. */
    if (prepare) {
        if (!prepare(transaction, task_id, context, prepared_workflow_id, error)) goto done;
        if (!uuid_text(prepared_workflow_id)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "prepared download workflow has invalid id");
            goto done;
        }
        workflow_id = prepared_workflow_id;
    }
    (void)snprintf(lease_seconds_text, sizeof(lease_seconds_text), "%u",
                   lease_seconds);
    const char *boot_value = has_boot_id ? boot_id : NULL;
    (void)snprintf(claim_sql,sizeof(claim_sql),"%s%s%s%s",
                   claim_prefix,claim_restricted,resident_scope,claim_suffix);
    if (!vr_db_transaction_query(transaction, claim_sql, 11,
            (const char *const[]){task_id, workflow_id, lease_seconds_text,
                                  boot_value, host, claim_kind,
                                  raw_proof?raw_proof[0]:NULL,raw_proof?raw_proof[1]:NULL,
                                  raw_proof?raw_proof[2]:NULL,raw_proof?raw_proof[3]:NULL,
                                  raw_proof?raw_proof[4]:NULL}, &result, error)) goto done;
    if (vr_db_result_type(result) != VR_DB_RESULT_ROWS ||
        vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 12U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download claim returned invalid rows");
        goto done;
    }
    if (vr_db_result_rows(result) == 1U) {
        if (local) {
            char *dest[]={local->id,local->key,local->sha,local->size};
            const size_t capacity[]={sizeof(local->id),sizeof(local->key),sizeof(local->sha),sizeof(local->size)};
            for (size_t i=0;i<4U;++i) {
                value=vr_db_result_value(result,0U,7U+i,NULL);
                if (!value || !*value || strlen(value)>=capacity[i]) {
                    vr_error_set(error,VR_ERROR_INTERNAL,"invalid claimed local raw proof");
                    goto done;
                }
                strcpy(dest[i],value);
            }
        }
        char *fields[7] = {0};
        int64_t generation;
        if (kind) {
            value = vr_db_result_value(result, 0U, 11U, NULL);
            if (value && strcmp(value,"ordinary")==0) *kind=VR_QUEUE_ORDINARY;
            else if (value && strcmp(value,"manual")==0) *kind=VR_QUEUE_MANUAL;
            else if (value && strcmp(value,"recovery")==0) *kind=VR_QUEUE_RECOVERY;
            else {
                vr_error_set(error,VR_ERROR_INTERNAL,"unknown download queue kind");
                goto done;
            }
        }
        for (size_t index = 0U; index < 7U; ++index) {
            value = vr_db_result_value(result, 0U, index, NULL);
            fields[index] = value == NULL ? NULL : strdup(value);
            if (value != NULL && fields[index] == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to copy claimed download lease");
                for (size_t cleanup = 0U; cleanup < 7U; ++cleanup) free(fields[cleanup]);
                goto done;
            }
        }
        if (fields[0] == NULL || !uuid_text(fields[0]) ||
            fields[1] == NULL || !uuid_text(fields[1]) ||
            fields[2] == NULL || !uuid_text(fields[2]) ||
            fields[3] == NULL || !uuid_text(fields[3]) ||
            !parse_i64_text(fields[4], &active) || active < 1 || active > INT32_MAX ||
            !parse_i64_text(fields[5], &limit) || limit < 1 || limit > INT32_MAX ||
            !parse_i64_text(fields[6], &generation) || generation < 1 || generation > INT32_MAX) {
            vr_error_set(error, VR_ERROR_INTERNAL, "claimed download lease fields are invalid");
            for (size_t index = 0U; index < 7U; ++index) free(fields[index]);
            goto done;
        }
        (void)snprintf(lease->job_id, sizeof(lease->job_id), "%s", fields[0]);
        (void)snprintf(lease->workflow_id, sizeof(lease->workflow_id), "%s", fields[1]);
        (void)snprintf(lease->task_id, sizeof(lease->task_id), "%s", fields[2]);
        (void)snprintf(lease->lease_token, sizeof(lease->lease_token), "%s", fields[3]);
        lease->attempts = (int32_t)active;
        lease->max_attempts = (int32_t)limit;
        lease->generation = (int32_t)generation;
        *claimed = true;
        for (size_t index = 0U; index < 7U; ++index) free(fields[index]);
    }
    vr_db_result_free(result);
    result = NULL;
    if (prepare && !*claimed) {
        okay = vr_db_transaction_rollback_checked(transaction);
        transaction = NULL;
        if (!okay) vr_error_set(error, VR_ERROR_INTERNAL, "download admission rollback unconfirmed");
        goto done;
    }
    if (local && *local->stop) {
        *claimed=false;
        okay=vr_db_transaction_rollback_checked(transaction);
        transaction=NULL;
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    okay = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL && !vr_db_transaction_rollback_checked(transaction) && prepare)
        vr_error_set(error, VR_ERROR_INTERNAL, "download admission rollback unconfirmed");
    if (!okay) {
        if (lease != NULL) memset(lease, 0, sizeof(*lease));
        if (claimed != NULL) *claimed = false;
    }
    return okay;
}

bool vr_download_start_manual(vr_db_pool *database, const char *task_id,
    unsigned int lease_seconds, vr_download_prepare_manual prepare, const void *context,
    vr_download_job_lease *lease, bool *claimed, vr_error *error) {
    if (!prepare) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "missing manual download preparation");
        return false;
    }
    return download_claim_scoped(database, task_id, NULL, lease_seconds, "manual",
                                 false, NULL, lease, claimed, NULL, NULL, prepare, context, error);
}

bool vr_download_claim_manual(vr_db_pool *database, const char *task_id,
                              const char *workflow_id, unsigned int lease_seconds,
                              vr_download_job_lease *lease, bool *claimed,
                              vr_error *error) {
    return download_claim_scoped(database, task_id, workflow_id, lease_seconds,
                                 "manual", false, NULL, lease, claimed, NULL, NULL, NULL, NULL, error);
}

bool vr_download_claim_manual_enqueued(vr_db_pool *database, const char *task_id,
    const char *workflow_id, unsigned int lease_seconds, const char *const raw_proof[5],
    vr_download_job_lease *lease, bool *claimed, vr_error *error) {
    if (!raw_proof || !raw_proof[0] || !raw_proof[1] || !raw_proof[2] ||
        !raw_proof[3] || !raw_proof[4]) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"manual enqueued claim requires exact raw proof");
        return false;
    }
    return download_claim_scoped(database,task_id,workflow_id,lease_seconds,
                                 "manual-enqueued",false,raw_proof,lease,claimed,NULL,NULL,NULL,NULL,error);
}

/* No independent native transfer owner/ingress qualification exists.  This
 * is intentionally hard false even if a future compile flag is supplied. */
bool vr_download_manual_transfer_authorized(void) { return false; }

bool vr_download_claim_manual_enqueued_transfer(vr_db_pool *database, const char *task_id,
    const char *workflow_id, unsigned int lease_seconds, const char *const raw_proof[5],
    vr_download_job_lease *lease, bool *claimed, vr_error *error) {
    if (!vr_download_manual_transfer_authorized()) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"manual enqueued transfer authority not qualified");
        return false;
    }
    if (!raw_proof || !raw_proof[4] || !*raw_proof[4] ||
        (raw_proof[0] ? !raw_proof[1] : (raw_proof[1]||raw_proof[2]||raw_proof[3]))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"manual enqueued transfer requires exact raw presence proof");
        return false;
    }
    return download_claim_scoped(database,task_id,workflow_id,lease_seconds,
                                 "manual-enqueued-transfer",false,raw_proof,lease,claimed,NULL,NULL,NULL,NULL,error);
}

bool vr_download_claim_resident(vr_db_pool *database, unsigned int lease_seconds,
                                vr_download_job_lease *lease, vr_download_queue_kind *kind,
                                bool *claimed, vr_error *error) {
    return download_claim_scoped(database, NULL, NULL, lease_seconds,
                                 "resident", true, NULL, lease, claimed, NULL, kind, NULL, NULL, error);
}

bool vr_download_claim_recovery(vr_db_pool *database, const char *task_id,
                                const char *workflow_id, unsigned int lease_seconds,
                                vr_download_job_lease *lease, bool *claimed,
                                vr_error *error) {
    return download_claim_scoped(database, task_id, workflow_id, lease_seconds,
                                 "recovery", false, NULL, lease, claimed, NULL, NULL, NULL, NULL, error);
}

bool vr_download_claim_ordinary(vr_db_pool *database, const char *task_id,
                                const char *workflow_id, unsigned int lease_seconds,
                                vr_download_job_lease *lease, bool *claimed,
                                vr_error *error) {
    return download_claim_scoped(database, task_id, workflow_id, lease_seconds,
                                 "ordinary", false, NULL, lease, claimed, NULL, NULL, NULL, NULL, error);
}

bool vr_download_claim_ordinary_next(vr_db_pool *database, unsigned int lease_seconds,
                                     vr_download_job_lease *lease, bool *claimed,
                                     vr_error *error) {
    return download_claim_scoped(database, NULL, NULL, lease_seconds,
                                 "ordinary", true, NULL, lease, claimed, NULL, NULL, NULL, NULL, error);
}

bool vr_download_claim_local(vr_db_pool *database, unsigned int seconds, vr_local_raw *raw,
                             vr_download_job_lease *lease, bool *claimed, vr_error *error) {
    return download_claim_scoped(database,NULL,NULL,seconds,"ordinary-local",true,NULL,lease,claimed,raw,NULL,NULL,NULL,error);
}

bool vr_download_queue_paused(vr_db_pool *database, bool *paused, vr_error *error) {
    vr_db_result *row = NULL;
    if (paused == NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing queue pause output");
        return false;
    }
    if (!vr_db_query_params(database,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb"
        " FROM app_settings WHERE key='workflow.global_pause'),false)",0,NULL,&row,error)) return false;
    const char *value = vr_db_result_value(row,0,0,NULL);
    const bool valid = value != NULL && (strcmp(value,"t")==0 || strcmp(value,"f")==0);
    if (valid) *paused = strcmp(value,"t")==0;
    vr_db_result_free(row);
    if (!valid) vr_error_set(error,VR_ERROR_INTERNAL,"invalid queue pause state");
    return valid;
}

bool vr_download_lease_heartbeat(vr_db_pool *database, const char *job_id,
                                 const char *lease_token,
                                 unsigned int lease_seconds, bool *held,
                                 vr_error *error) {
    static const char sql[] =
        "UPDATE vr2_jobs j SET lease_until=clock_timestamp()+($3::bigint*interval '1 second'),"
        "updated_at=now() WHERE j.id=$1::uuid AND j.lease_token=$2::uuid"
        " AND j.lease_until>clock_timestamp() AND j.state='running' AND j.stage='download'"
        " AND EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
        " WHERE w.id=j.workflow_id AND w.state='running' AND w.current_stage=j.stage"
        " AND w.generation=j.generation AND t.runtime_owner='rust'"
        " AND t.status<>'canceled'::task_status)";
    char lease_seconds_text[16];
    vr_db_result *result = NULL;
    unsigned long changed = 0UL;
    if (held != NULL) *held = false;
    if (database == NULL || !uuid_text(job_id) || !uuid_text(lease_token) ||
        lease_seconds < 30U || lease_seconds > 3600U || held == NULL ||
        error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid download heartbeat arguments");
        return false;
    }
    (void)snprintf(lease_seconds_text, sizeof(lease_seconds_text), "%u",
                   lease_seconds);
    if (!vr_db_query_params(database, sql, 3,
            (const char *const[]){job_id, lease_token, lease_seconds_text},
            &result, error)) return false;
    bool okay = vr_db_result_affected_rows(result, &changed);
    vr_db_result_free(result);
    if (!okay) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to inspect download heartbeat update");
        return false;
    }
    *held = changed == 1UL;
    vr_error_clear(error);
    return true;
}
