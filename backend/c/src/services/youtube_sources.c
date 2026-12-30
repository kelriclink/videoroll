#define _GNU_SOURCE

#include "videoroll/youtube_sources.h"
#include "videoroll/v2_youtube_manual_scan_draft.h"
#include <sys/syscall.h>

#include "videoroll/crypto.h"
#include "videoroll/agent_verification.h"
#include "subtitle_request.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/download_reuse.h"
#include "videoroll/json.h"
#include "videoroll/catalog_dns.h"
#include "videoroll/management.h"
#include "videoroll/secret_compat.h"
#include "videoroll/settings_youtube.h"
#include "videoroll/storage.h"
#include "youtube_direct_rss_transport.h"
#include "youtube_subscription_startup.h"
#include "subscription_intake_heartbeat.h"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <unicode/utf8.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VR_DOWNLOAD_OUTPUT_LINE_LIMIT 8192U
#define VR_DOWNLOAD_READ_QUANTUM 4096U
#define VR_DOWNLOAD_FRAME_QUANTUM 8U
#define VR_YOUTUBE_SOURCES_JSON_LIMIT (2U * 1024U * 1024U)
#define VR_YOUTUBE_RESOLVER_OUTPUT_LIMIT (1024U * 1024U)
#define VR_YOUTUBE_RESOLVER_TIMEOUT_SECONDS 45.0
#define VR_YOUTUBE_METADATA_OUTPUT_LIMIT (64U * 1024U * 1024U)
#define VR_YOUTUBE_METADATA_TIMEOUT_SECONDS 90.0
#define VR_YOUTUBE_SCAN_OUTPUT_LIMIT (20U * 1024U * 1024U)
#define VR_YOUTUBE_SCAN_TIMEOUT_SECONDS 240.0

extern char **environ;

static const char source_fields_sql[] =
    "SELECT id::text AS id,source_type::text AS source_type,source_id,"
    "COALESCE(NULLIF(trim(source_url),''),CASE WHEN source_type='channel'::youtube_source_type "
    "THEN 'https://www.youtube.com/channel/'||source_id "
    "ELSE 'https://www.youtube.com/playlist?list='||source_id END) AS source_url,"
    "display_name,license::text AS license,proof_url,enabled,scan_interval_minutes,scan_limit,"
    "auto_process,(scan_lock_owner IS NOT NULL AND scan_lock_until>now()) AS scan_running,"
    "last_scan_started_at,last_scan_finished_at,last_scan_discovered_count,"
    "last_scan_created_count,last_scan_started_pipeline_count,last_scan_skipped_duplicates,"
    "last_scan_error,last_nonempty_scan_finished_at,last_nonempty_discovered_count,"
    "total_scan_count,total_failed_scan_count,total_created_count,total_started_pipeline_count,"
    "created_at,updated_at FROM youtube_sources";

typedef struct {
    const char *value;
    char *owned;
    bool present;
} vr_patch_text;

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} vr_source_args;

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} vr_source_buffer;

typedef struct {
    char kind[9];
    char id[129];
    char *title;
} vr_resolved_source;

typedef struct {
    char id[12];
    bool has_published_at;
    int64_t published_at;
    uint32_t published_nanoseconds;
    size_t sequence;
    bool ingested;
} vr_scan_video;

typedef struct {
    vr_scan_video *items;
    size_t count;
    size_t capacity;
    size_t *slots;
    size_t slot_count;
} vr_scan_feed;

static bool trimmed_copy(const char *text, size_t length, size_t max_characters,
                         char **copy, vr_error *error);
static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width);

static void source_buffer_clear(vr_source_buffer *buffer) {
    free(buffer->data);
    memset(buffer, 0, sizeof(*buffer));
}

static bool source_buffer_append(vr_source_buffer *buffer, const char *text,
                                 size_t length, vr_error *error) {
    size_t needed;
    size_t capacity;
    char *resized;
    if (length > VR_YOUTUBE_SOURCES_JSON_LIMIT - buffer->length) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube source resolver arguments are too large");
        return false;
    }
    needed = buffer->length + length;
    if (needed == 0U) return true;
    if (needed > buffer->capacity) {
        capacity = buffer->capacity == 0U ? 128U : buffer->capacity;
        while (capacity < needed) {
            if (capacity > VR_YOUTUBE_SOURCES_JSON_LIMIT / 2U) {
                capacity = VR_YOUTUBE_SOURCES_JSON_LIMIT;
                break;
            }
            capacity *= 2U;
        }
        resized = realloc(buffer->data, capacity + 1U);
        if (resized == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to allocate YouTube source resolver arguments");
            return false;
        }
        buffer->data = resized;
        buffer->capacity = capacity;
    }
    if (length != 0U) memcpy(buffer->data + buffer->length, text, length);
    buffer->length = needed;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool source_buffer_append_cstr(vr_source_buffer *buffer, const char *text,
                                      vr_error *error) {
    return source_buffer_append(buffer, text, strlen(text), error);
}

static bool source_args_add(vr_source_args *arguments, const char *text,
                            size_t length, vr_error *error) {
    char **resized;
    char *copy;
    size_t capacity;
    if (memchr(text, '\0', length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube extractor argument contains a NUL character");
        return false;
    }
    if (arguments->count + 2U > arguments->capacity) {
        capacity = arguments->capacity == 0U ? 8U : arguments->capacity * 2U;
        if (capacity < arguments->count + 2U ||
            capacity > SIZE_MAX / sizeof(*resized)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "YouTube source resolver argument list is too large");
            return false;
        }
        resized = realloc(arguments->items, capacity * sizeof(*resized));
        if (resized == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to allocate YouTube source resolver arguments");
            return false;
        }
        arguments->items = resized;
        arguments->capacity = capacity;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy YouTube source resolver argument");
        return false;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    arguments->items[arguments->count++] = copy;
    arguments->items[arguments->count] = NULL;
    return true;
}

static bool source_args_add_cstr(vr_source_args *arguments, const char *text,
                                 vr_error *error) {
    return source_args_add(arguments, text, strlen(text), error);
}

static void source_args_clear(vr_source_args *arguments) {
    size_t index;
    for (index = 0U; index < arguments->count; ++index) free(arguments->items[index]);
    free(arguments->items);
    memset(arguments, 0, sizeof(*arguments));
}

static bool source_id_valid(const char *kind, const char *identifier,
                            size_t length) {
    static const char *const playlist_prefixes[] = {
        "PL", "UU", "LL", "FL", "RD", "OLAK5uy_"
    };
    size_t index;
    bool valid_prefix = false;
    if (kind == NULL || identifier == NULL || length > 128U) return false;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)identifier[index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'_' || byte == (unsigned char)'-')) return false;
    }
    if (strcmp(kind, "channel") == 0)
        return length >= 16U && length >= 2U && identifier[0] == 'U' && identifier[1] == 'C';
    if (strcmp(kind, "playlist") != 0 || length < 12U) return false;
    for (index = 0U; index < sizeof(playlist_prefixes) / sizeof(playlist_prefixes[0]); ++index) {
        const size_t prefix_length = strlen(playlist_prefixes[index]);
        if (length >= prefix_length && memcmp(identifier, playlist_prefixes[index], prefix_length) == 0) {
            valid_prefix = true;
            break;
        }
    }
    return valid_prefix;
}

static bool starts_with(const char *text, const char *prefix) {
    const size_t prefix_length = strlen(prefix);
    return strncmp(text, prefix, prefix_length) == 0;
}

static bool url_decode(const char *encoded, size_t encoded_length,
                       char **decoded, size_t *decoded_length,
                       vr_error *error) {
    int output_length = 0;
    char *output;
    *decoded = NULL;
    *decoded_length = 0U;
    if (encoded_length > (size_t)INT_MAX) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source URL is too long");
        return false;
    }
    output = curl_easy_unescape(NULL, encoded, (int)encoded_length, &output_length);
    if (output == NULL || output_length < 0) {
        if (output != NULL) curl_free(output);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to decode YouTube source URL");
        return false;
    }
    if (memchr(output, '\0', (size_t)output_length) != NULL) {
        curl_free(output);
        return true;
    }
    *decoded = output;
    *decoded_length = (size_t)output_length;
    return true;
}

static bool query_parameter(const char *query, const char *wanted,
                            char **value, size_t *value_length,
                            vr_error *error) {
    size_t cursor = 0U;
    const size_t query_length = strlen(query);
    *value = NULL;
    *value_length = 0U;
    while (cursor <= query_length) {
        size_t end = cursor;
        size_t equals;
        char *key = NULL;
        size_t key_length = 0U;
        while (end < query_length && query[end] != '&') ++end;
        equals = cursor;
        while (equals < end && query[equals] != '=') ++equals;
        if (!url_decode(query + cursor, equals - cursor, &key, &key_length, error)) return false;
        if (key != NULL && key_length == strlen(wanted) &&
            memcmp(key, wanted, key_length) == 0) {
            const size_t value_start = equals < end ? equals + 1U : end;
            curl_free(key);
            return url_decode(query + value_start, end - value_start,
                              value, value_length, error);
        }
        if (key != NULL) curl_free(key);
        if (end == query_length) break;
        cursor = end + 1U;
    }
    return true;
}

static bool source_url_parse(CURLU **url, const char *normalized,
                             bool direct, vr_error *error) {
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *password = NULL;
    bool allowed;
    *url = curl_url();
    if (*url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube source URL");
        return false;
    }
    if (curl_url_set(*url, CURLUPART_URL, normalized, 0U) != CURLUE_OK ||
        curl_url_get(*url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(*url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        curl_free(scheme);
        curl_free(host);
        curl_url_cleanup(*url);
        *url = NULL;
        return true;
    }
    (void)curl_url_get(*url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(*url, CURLUPART_PASSWORD, &password, 0U);
    allowed = strcasecmp(scheme, "https") == 0 &&
              (strcasecmp(host, "youtube.com") == 0 ||
               strcasecmp(host, "www.youtube.com") == 0 ||
               strcasecmp(host, "m.youtube.com") == 0) &&
              (user == NULL || user[0] == '\0') && password == NULL;
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(password);
    if (!allowed) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     direct ? "source_url must use the YouTube HTTPS website"
                            : "source_url must point to YouTube HTTPS");
        curl_url_cleanup(*url);
        *url = NULL;
        return false;
    }
    return true;
}

static bool youtube_video_id_valid(const char *identifier, size_t length) {
    size_t index;
    if (identifier == NULL || length != 11U) return false;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)identifier[index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'_' || byte == (unsigned char)'-')) return false;
    }
    return true;
}

bool vr_youtube_video_id_from_url(const char *raw, char output[12],
                                  vr_error *error) {
    CURLU *url = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *password = NULL;
    char *path = NULL;
    char *query_text = NULL;
    char *identifier = NULL;
    size_t identifier_length = 0U;
    const char *cursor;
    const char *first_end;
    bool accepted_host;
    bool identifier_from_curl = false;
    bool succeeded = false;
    if (!vr_curl_runtime_init(error)) return false;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube URL");
        goto done;
    }
    if (curl_url_set(url, CURLUPART_URL, raw, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "source must use HTTP(S)");
        goto done;
    }
    accepted_host = strcasecmp(host, "youtube.com") == 0 ||
                    strcasecmp(host, "www.youtube.com") == 0 ||
                    strcasecmp(host, "m.youtube.com") == 0 ||
                    strcasecmp(host, "music.youtube.com") == 0 ||
                    strcasecmp(host, "youtu.be") == 0 ||
                    strcasecmp(host, "www.youtu.be") == 0;
    if (!accepted_host) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "only YouTube video sources are accepted");
        goto done;
    }
    if ((user != NULL && user[0] != '\0') || password != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "credentials in URL are not supported");
        goto done;
    }
    if (curl_url_get(url, CURLUPART_PATH, &path, 0U) != CURLUE_OK) path = strdup("");
    if (path == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to read YouTube URL path");
        goto done;
    }
    cursor = path;
    if (*cursor == '/') ++cursor;
    first_end = cursor;
    while (*first_end != '\0' && *first_end != '/') ++first_end;
    if (strcasecmp(host, "youtu.be") == 0 ||
        strcasecmp(host, "www.youtu.be") == 0) {
        identifier_length = (size_t)(first_end - cursor);
        identifier = strndup(cursor, identifier_length);
    } else if ((size_t)(first_end - cursor) == strlen("watch") &&
               memcmp(cursor, "watch", strlen("watch")) == 0) {
        if (curl_url_get(url, CURLUPART_QUERY, &query_text, 0U) == CURLUE_OK &&
            !query_parameter(query_text, "v", &identifier,
                             &identifier_length, error)) goto done;
        identifier_from_curl = identifier != NULL;
    } else if (((size_t)(first_end - cursor) == strlen("shorts") &&
                memcmp(cursor, "shorts", strlen("shorts")) == 0) ||
               ((size_t)(first_end - cursor) == strlen("live") &&
                memcmp(cursor, "live", strlen("live")) == 0) ||
               ((size_t)(first_end - cursor) == strlen("embed") &&
                memcmp(cursor, "embed", strlen("embed")) == 0)) {
        cursor = *first_end == '/' ? first_end + 1 : first_end;
        first_end = cursor;
        while (*first_end != '\0' && *first_end != '/') ++first_end;
        identifier_length = (size_t)(first_end - cursor);
        identifier = strndup(cursor, identifier_length);
    }
    if (identifier == NULL || !youtube_video_id_valid(identifier, identifier_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "URL is not a single YouTube video with a valid video ID");
        goto done;
    }
    memcpy(output, identifier, 11U);
    output[11] = '\0';
    succeeded = true;
done:
    free(scheme);
    free(host);
    free(user);
    free(password);
    free(path);
    free(query_text);
    if (identifier != NULL) {
        if (identifier_from_curl) curl_free(identifier);
        else free(identifier);
    }
    curl_url_cleanup(url);
    return succeeded;
}

static bool verify_ingest_proof(const char *text, size_t length,
                                char **proof, vr_error *error) {
    CURLU *url = NULL;
    char *trimmed = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *password = NULL;
    char *copy = NULL;
    bool succeeded = false;
    *proof = NULL;
    if (length > 2048U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "proof URL too long");
        return false;
    }
    if (memchr(text, '\0', length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "proof URL must be HTTP(S) without credentials");
        return false;
    }
    if (!trimmed_copy(text, length, SIZE_MAX, &trimmed, error)) return false;
    if (trimmed == NULL) return true;
    free(trimmed);
    if (!vr_curl_runtime_init(error)) return false;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse proof URL");
        goto done;
    }
    if (curl_url_set(url, CURLUPART_URL, text, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proof URL");
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if ((strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) ||
        (user != NULL && user[0] != '\0') || password != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "proof URL must be HTTP(S) without credentials");
        goto done;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy proof URL");
        goto done;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    *proof = copy;
    copy = NULL;
    succeeded = true;
done:
    free(copy);
    free(scheme);
    free(host);
    free(user);
    free(password);
    curl_url_cleanup(url);
    return succeeded;
}

static bool normalize_direct_source_url(const char *raw, char **normalized,
                                        vr_error *error) {
    const char *prefix = NULL;
    size_t prefix_length;
    size_t raw_length;
    char *result;
    *normalized = NULL;
    if (raw[0] == '@') prefix = "https://www.youtube.com/";
    else if (starts_with(raw, "youtube.com/") ||
             starts_with(raw, "www.youtube.com/") ||
             starts_with(raw, "m.youtube.com/")) prefix = "https://";
    prefix_length = prefix == NULL ? 0U : strlen(prefix);
    raw_length = strlen(raw);
    if (raw_length > SIZE_MAX - prefix_length - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube source URL is too large");
        return false;
    }
    result = malloc(prefix_length + raw_length + 1U);
    if (result == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize YouTube source URL");
        return false;
    }
    if (prefix != NULL) memcpy(result, prefix, prefix_length);
    memcpy(result + prefix_length, raw, raw_length + 1U);
    *normalized = result;
    return true;
}

static bool normalize_resolver_source_url(const char *raw, char **normalized,
                                          vr_error *error) {
    const char *prefix = NULL;
    size_t prefix_length;
    size_t raw_length;
    char *result;
    *normalized = NULL;
    if (raw[0] == '@') prefix = "https://www.youtube.com/";
    else if (starts_with(raw, "youtube.com/")) prefix = "https://";
    prefix_length = prefix == NULL ? 0U : strlen(prefix);
    raw_length = strlen(raw);
    if (raw_length > SIZE_MAX - prefix_length - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube source URL is too large");
        return false;
    }
    result = malloc(prefix_length + raw_length + 1U);
    if (result == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize YouTube source URL");
        return false;
    }
    if (prefix != NULL) memcpy(result, prefix, prefix_length);
    memcpy(result + prefix_length, raw, raw_length + 1U);
    *normalized = result;
    return true;
}

static bool direct_source(const char *raw, vr_resolved_source *resolved,
                          bool *found, vr_error *error) {
    CURLU *url = NULL;
    char *normalized = NULL;
    char *query = NULL;
    char *path = NULL;
    char *identifier = NULL;
    size_t identifier_length = 0U;
    size_t raw_length = strlen(raw);
    *found = false;
    if (source_id_valid("channel", raw, raw_length)) {
        memcpy(resolved->kind, "channel", sizeof("channel"));
        memcpy(resolved->id, raw, raw_length + 1U);
        *found = true;
        return true;
    }
    if (source_id_valid("playlist", raw, raw_length)) {
        memcpy(resolved->kind, "playlist", sizeof("playlist"));
        memcpy(resolved->id, raw, raw_length + 1U);
        *found = true;
        return true;
    }
    if (!normalize_direct_source_url(raw, &normalized, error)) return false;
    if (!vr_curl_runtime_init(error)) {
        free(normalized);
        return false;
    }
    if (!source_url_parse(&url, normalized, true, error)) {
        free(normalized);
        return false;
    }
    free(normalized);
    if (url == NULL) return true;
    if (curl_url_get(url, CURLUPART_QUERY, &query, 0U) == CURLUE_OK && query != NULL) {
        if (!query_parameter(query, "list", &identifier, &identifier_length, error)) goto fail;
        if (identifier != NULL && source_id_valid("playlist", identifier, identifier_length)) {
            memcpy(resolved->kind, "playlist", sizeof("playlist"));
            memcpy(resolved->id, identifier, identifier_length);
            resolved->id[identifier_length] = '\0';
            *found = true;
            goto done;
        }
        curl_free(identifier);
        identifier = NULL;
        if (!query_parameter(query, "channel_id", &identifier,
                             &identifier_length, error)) goto fail;
        if (identifier != NULL && source_id_valid("channel", identifier, identifier_length)) {
            memcpy(resolved->kind, "channel", sizeof("channel"));
            memcpy(resolved->id, identifier, identifier_length);
            resolved->id[identifier_length] = '\0';
            *found = true;
            goto done;
        }
    }
    if (curl_url_get(url, CURLUPART_PATH, &path, 0U) == CURLUE_OK && path != NULL) {
        const char *first = path;
        const char *second;
        const char *end;
        if (*first == '/') ++first;
        second = strchr(first, '/');
        if (second != NULL && (size_t)(second - first) == strlen("channel") &&
            memcmp(first, "channel", strlen("channel")) == 0) {
            const size_t id_start = (size_t)(second - path) + 1U;
            end = strchr(path + id_start, '/');
            identifier_length = end == NULL ? strlen(path + id_start)
                                              : (size_t)(end - (path + id_start));
            if (source_id_valid("channel", path + id_start, identifier_length)) {
                memcpy(resolved->kind, "channel", sizeof("channel"));
                memcpy(resolved->id, path + id_start, identifier_length);
                resolved->id[identifier_length] = '\0';
                *found = true;
            }
        }
    }
done:
    curl_free(identifier);
    curl_free(query);
    curl_free(path);
    curl_url_cleanup(url);
    return true;
fail:
    curl_free(identifier);
    curl_free(query);
    curl_free(path);
    curl_url_cleanup(url);
    return false;
}

static bool append_extractor_group(const vr_json_document *document,
                                   const char *extractor, size_t extractor_length,
                                   vr_json_value options, bool has_options,
                                   bool compatibility, const char *fallback_clients,
                                   vr_source_args *arguments,
                                   vr_error *error) {
    vr_source_buffer fields = {0};
    vr_source_buffer argument = {0};
    size_t option_count = 0U;
    size_t option_index;
    bool is_youtube = extractor_length == strlen("youtube") &&
                      memcmp(extractor, "youtube", strlen("youtube")) == 0;
    bool succeeded = false;
    if (!has_options || !vr_json_value_is_object(document, options)) {
        if (!((compatibility || fallback_clients != NULL) && is_youtube)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "extractor arguments must be objects");
            goto done;
        }
    } else {
        option_count = vr_json_value_size(document, options);
        for (option_index = 0U; option_index < option_count; ++option_index) {
            const char *key = NULL;
            size_t key_length = 0U;
            vr_json_value list;
            size_t item_count;
            size_t item_index;
            if (!vr_json_object_entry_at(document, options, option_index,
                                         &key, &key_length, &list)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "extractor arguments must be objects");
                goto done;
            }
            if ((compatibility || fallback_clients != NULL) && is_youtube &&
                key_length == strlen("player_client") &&
                memcmp(key, "player_client", key_length) == 0) continue;
            if (!vr_json_value_is_array(document, list)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "extractor argument values must be lists");
                goto done;
            }
            if (fields.length != 0U && !source_buffer_append_cstr(&fields, ";", error))
                goto done;
            if (!source_buffer_append(&fields, key, key_length, error) ||
                !source_buffer_append_cstr(&fields, "=", error)) goto done;
            item_count = vr_json_value_size(document, list);
            for (item_index = 0U; item_index < item_count; ++item_index) {
                vr_json_value item = vr_json_array_get_value(document, list, item_index);
                const char *text = NULL;
                size_t text_length = 0U;
                if (!vr_json_value_is_string(document, item, &text, &text_length)) {
                    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                                 "extractor argument must be a string");
                    goto done;
                }
                if (item_index != 0U && !source_buffer_append_cstr(&fields, ",", error))
                    goto done;
                if (!source_buffer_append(&fields, text, text_length, error)) goto done;
            }
        }
    }
    if (compatibility && is_youtube) {
        if (fields.length != 0U && !source_buffer_append_cstr(&fields, ";", error)) goto done;
        if (!source_buffer_append_cstr(&fields,
                                       "player_client=default,web_embedded", error)) goto done;
    } else if (fallback_clients != NULL && is_youtube) {
        if (fields.length != 0U && !source_buffer_append_cstr(&fields, ";", error)) goto done;
        if (!source_buffer_append_cstr(&fields, "player_client=", error) ||
            !source_buffer_append_cstr(&fields, fallback_clients, error)) goto done;
    }
    if (fields.length == 0U) {
        succeeded = true;
        goto done;
    }
    if (!source_buffer_append(&argument, extractor, extractor_length, error) ||
        !source_buffer_append_cstr(&argument, ":", error) ||
        !source_buffer_append(&argument, fields.data, fields.length, error) ||
        !source_args_add_cstr(arguments, "--extractor-args", error) ||
        !source_args_add(arguments, argument.data, argument.length, error)) goto done;
    succeeded = true;
done:
    source_buffer_clear(&fields);
    source_buffer_clear(&argument);
    return succeeded;
}

static bool build_extractor_args(bool compatibility, const char *fallback_clients,
                                 vr_source_args *arguments,
                                 vr_error *error) {
    const char *raw = getenv("YOUTUBE_EXTRACTOR_ARGS_JSON");
    vr_json_document *document = NULL;
    vr_json_value root;
    size_t length = raw == NULL ? 0U : strlen(raw);
    size_t entry_count;
    size_t entry_index;
    bool youtube_found = false;
    bool succeeded = false;
    if (length == 0U) {
        if (compatibility || fallback_clients != NULL)
            return append_extractor_group(NULL, "youtube", strlen("youtube"),
                                          NULL, false, compatibility, fallback_clients,
                                          arguments, error);
        return true;
    }
    if (!vr_json_parse(raw, length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                       &document, error)) return false;
    if (!vr_json_root_is_object(document)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YOUTUBE_EXTRACTOR_ARGS_JSON must be a JSON object");
        goto done;
    }
    root = vr_json_root_value(document);
    entry_count = vr_json_value_size(document, root);
    for (entry_index = 0U; entry_index < entry_count; ++entry_index) {
        const char *extractor = NULL;
        size_t extractor_length = 0U;
        vr_json_value options;
        bool is_youtube;
        if (!vr_json_object_entry_at(document, root, entry_index,
                                     &extractor, &extractor_length, &options)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "YOUTUBE_EXTRACTOR_ARGS_JSON must be a JSON object");
            goto done;
        }
        is_youtube = extractor_length == strlen("youtube") &&
                     memcmp(extractor, "youtube", strlen("youtube")) == 0;
        if (is_youtube) youtube_found = true;
        if (!append_extractor_group(document, extractor, extractor_length,
                                    options, true, compatibility && is_youtube,
                                    fallback_clients != NULL && is_youtube
                                        ? fallback_clients : NULL,
                                    arguments, error)) goto done;
    }
    if ((compatibility || fallback_clients != NULL) && !youtube_found &&
        !append_extractor_group(document, "youtube", strlen("youtube"),
                                NULL, false, compatibility, fallback_clients,
                                arguments, error)) goto done;
    succeeded = true;
done:
    vr_json_document_free(document);
    return succeeded;
}

static const char source_default_user_agent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
static bool add_transport_args(vr_source_args *arguments, vr_error *error) {
    const char *user_agent = getenv("YOUTUBE_USER_AGENT");
    const char *raw_timeout = getenv("YTDLP_SOCKET_TIMEOUT_SECONDS");
    double timeout_value = 20.0;
    bool include_timeout = true;
    char timeout_text[64];
    char *end = NULL;
    if (user_agent == NULL) user_agent = source_default_user_agent;
    if (!source_args_add_cstr(arguments, "--retries", error) ||
        !source_args_add_cstr(arguments, "3", error) ||
        !source_args_add_cstr(arguments, "--fragment-retries", error) ||
        !source_args_add_cstr(arguments, "3", error) ||
        !source_args_add_cstr(arguments, "--user-agent", error) ||
        !source_args_add_cstr(arguments, user_agent, error)) return false;
    if (raw_timeout != NULL && raw_timeout[0] != '\0' &&
        !isspace((unsigned char)raw_timeout[0])) {
        errno = 0;
        const double parsed = strtod(raw_timeout, &end);
        if (end != raw_timeout && end != NULL && *end == '\0') {
            if (errno == 0 && isfinite(parsed) && parsed > 0.0) {
                timeout_value = parsed;
            } else {
                include_timeout = false;
            }
        }
    }
    if (!include_timeout) return true;
    (void)snprintf(timeout_text, sizeof(timeout_text), "%.15g", timeout_value);
    return source_args_add_cstr(arguments, "--socket-timeout", error) &&
           source_args_add_cstr(arguments, timeout_text, error);
}

static double monotonic_seconds(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0.0;
    return (double)value.tv_sec + (double)value.tv_nsec / 1000000000.0;
}

static bool append_capture(vr_source_buffer *output, const char *data,
                           size_t length, size_t output_limit, bool *too_large) {
    size_t capacity;
    char *resized;
    if (length > output_limit - output->length) {
        *too_large = true;
        return false;
    }
    if (output->length + length > output->capacity) {
        capacity = output->capacity == 0U ? 4096U : output->capacity;
        while (capacity < output->length + length) capacity *= 2U;
        if (capacity > output_limit) capacity = output_limit;
        resized = realloc(output->data, capacity + 1U);
        if (resized == NULL) return false;
        output->data = resized;
        output->capacity = capacity;
    }
    memcpy(output->data + output->length, data, length);
    output->length += length;
    output->data[output->length] = '\0';
    return true;
}

typedef struct {
    vr_db_pool *database;
    const vr_config *config;
    const vr_download_job_lease *lease;
    bool *suspended;
    double pause_at, heartbeat_at;
} metadata_process_control;

static bool metadata_process_active(metadata_process_control *control,vr_error *error) {
    if (control==NULL) return true;
    const double now=monotonic_seconds();
    if (now>=control->pause_at) {
        if (!vr_download_queue_paused(control->database,control->suspended,error)) {
            vr_error_set(error,VR_ERROR_INTERNAL,"metadata worker pause check failed");return false;
        }
        if (*control->suspended) {
            vr_error_set(error,VR_ERROR_CONFLICT,"global queue paused");
            return false;
        }
        control->pause_at=now+5.0;
    }
    if (now>=control->heartbeat_at) {
        bool held=false;
        if (!vr_download_lease_heartbeat(control->database,control->lease->job_id,
                control->lease->lease_token,control->config->job_lease_seconds,&held,error)) {
            vr_error_set(error,VR_ERROR_INTERNAL,"metadata worker heartbeat failed");return false;
        }
        if (!held) {
            vr_error_set(error,VR_ERROR_CONFLICT,"download lease lost during metadata extraction");
            return false;
        }
        control->heartbeat_at=now+30.0;
    }
    return true;
}

typedef struct {
    const vr_subscription_worker *worker;
    vr_youtube_subscription_due *claim;
    double probe_at,heartbeat_at;
    bool failed; /* confirmed timeout/overflow only, after exact cleanup */
} flat_process_control;
static bool flat_process_active(flat_process_control *flat,vr_error *error);

/* Require exclusive child ownership. Keep the leader unreaped (and its
 * group id pinned) while draining stdout, including inherited writers. */
static int flat_child_exited(pid_t child){
    siginfo_t info={0};
    int rc;
    do rc=waitid(P_PID,(id_t)child,&info,WEXITED|WNOHANG|WNOWAIT);while(rc<0&&errno==EINTR);
    return rc<0?-1:info.si_pid==child;
}
static bool flat_child_cleanup(pid_t child,int *status){
    if(flat_child_exited(child)<0)return false; /* never signal an unowned id */
    bool ok=kill(-child,SIGKILL)==0||errno==ESRCH;
    if(kill(child,SIGKILL)!=0&&errno!=ESRCH)ok=false;
    pid_t waited;
    do waited=waitpid(child,status,0);while(waited<0&&errno==EINTR);
    return waited==child&&ok;
}

static bool run_source_process_controlled(vr_source_args *arguments, size_t output_limit,
                               double timeout_seconds, const char *timeout_message,
                               vr_error_code size_code, const char *size_message,
                               char **output,
                               size_t *output_length, int *exit_code,
                               metadata_process_control *control, flat_process_control *flat, vr_error *error) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    int output_pipe[2] = {-1, -1};
    int spawn_error;
    int child_status = 0;
    int flags;
    pid_t child;
    bool actions_initialized = false;
    bool child_done = false;
    bool pipe_done = false;
    bool timed_out = false;
    bool too_large = false;
    bool capture_failed = false;
    bool interrupted = false;
    bool attr_initialized = false;
    vr_source_buffer captured = {0};
    double start = monotonic_seconds();
    double deadline = start + timeout_seconds;
    *output = NULL;
    *output_length = 0U;
    *exit_code = -1;
    if (!metadata_process_active(control,error)) return false;
    if ((flat&&start<=0) || (flat?pipe2(output_pipe,O_CLOEXEC):pipe(output_pipe)) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube source resolver");
        return false;
    }
    flags = fcntl(output_pipe[0], F_GETFL, 0);
    if ((flat && (output_pipe[0]<3 || output_pipe[1]<3)) || flags < 0 ||
        fcntl(output_pipe[0], F_SETFL, flags | O_NONBLOCK) < 0 ||
        posix_spawn_file_actions_init(&actions) != 0) {
        close(output_pipe[0]);
        close(output_pipe[1]);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube source resolver");
        return false;
    }
    actions_initialized = true;
    spawn_error = posix_spawn_file_actions_adddup2(&actions, output_pipe[1], STDOUT_FILENO);
    if (spawn_error == 0)
        spawn_error = posix_spawn_file_actions_addclose(&actions, output_pipe[0]);
    if (spawn_error == 0)
        spawn_error = posix_spawn_file_actions_addclose(&actions, output_pipe[1]);
    if (spawn_error == 0)
        spawn_error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO,
                                                       "/dev/null", O_RDONLY, 0);
    if (spawn_error == 0)
        spawn_error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO,
                                                       "/dev/null", O_WRONLY, 0);
    if (spawn_error != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(output_pipe[0]);
        close(output_pipe[1]);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube source resolver");
        return false;
    }
    if (control||flat) {
        spawn_error=posix_spawnattr_init(&attr);
        if (spawn_error==0) {
            attr_initialized=true;
            spawn_error=posix_spawnattr_setpgroup(&attr,0);
            if (spawn_error==0) spawn_error=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);
        }
    }
    if (flat) {
        /* No inherited DB sockets, caller cwd, proxy, HOME configuration,
         * Python overrides or credentials. Never search PATH for the binary. */
        char *const env[]={"PATH=/usr/bin:/bin","HOME=/nonexistent","LC_ALL=C.UTF-8",
                           "PYTHONNOUSERSITE=1",NULL};
        if (!spawn_error)spawn_error=posix_spawn_file_actions_addchdir_np(&actions,"/");
        if (!spawn_error)spawn_error=posix_spawn_file_actions_addclosefrom_np(&actions,3);
        if (!spawn_error&&!flat_process_active(flat,error))spawn_error=ECANCELED;
        if (!spawn_error)spawn_error=posix_spawn(&child,arguments->items[0],&actions,&attr,arguments->items,env);
    } else if (spawn_error==0)
        spawn_error = posix_spawnp(&child, arguments->items[0], &actions,
                                   control!=NULL?&attr:NULL,arguments->items,environ);
    if (attr_initialized) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    actions_initialized = false;
    if (close(output_pipe[1])!=0&&flat)capture_failed=true;
    output_pipe[1] = -1;
    if (spawn_error != 0) {
        close(output_pipe[0]);
        if (!flat||error->code==VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube source resolver");
        return false;
    }
    while (!capture_failed && !(child_done && pipe_done)) {
        char chunk[8192];
        ssize_t bytes_read;
        /* Bound each drain turn so continuous stdout cannot starve pause/lease checks. */
        for (unsigned reads=0; !pipe_done && reads<32U; ++reads) {
            bytes_read = read(output_pipe[0], chunk, sizeof(chunk));
            if (bytes_read > 0) {
                if (!append_capture(&captured, chunk, (size_t)bytes_read,
                                    output_limit, &too_large)) {
                    if (!too_large) capture_failed = true;
                    break;
                }
            } else if (bytes_read == 0) {
                pipe_done = true;
                if (control!=NULL) deadline=monotonic_seconds()+30.0;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                capture_failed = true;
                break;
            }
        }
        if (too_large || capture_failed) break;
        if (!metadata_process_active(control,error)||(flat&&!flat_process_active(flat,error))) {
            interrupted=true;break;
        }
        if (flat) {
            if (monotonic_seconds()>=deadline) {timed_out=true;break;}
            if (pipe_done) {
                int exited=flat_child_exited(child);
                if (exited<0) {capture_failed=true;break;}
                child_done=exited!=0;
            }
        } else if (!child_done) {
            pid_t waited = waitpid(child, &child_status, WNOHANG);
            if (waited == child) child_done = true;
            else if (waited < 0 && errno != EINTR) {
                capture_failed = true;
                break;
            }
        }
        if (child_done && pipe_done) break;
        if (monotonic_seconds() >= deadline) {
            timed_out = true;
            break;
        }
        {
            struct pollfd descriptor;
            descriptor.fd = pipe_done?-1:output_pipe[0];
            descriptor.events = POLLIN | POLLHUP;
            descriptor.revents = 0;
            if (poll(&descriptor, 1U, 100) < 0 && errno != EINTR) {
                capture_failed = true;
                break;
            }
        }
    }
    if (flat) {
        if (!flat_child_cleanup(child,&child_status))capture_failed=true;
    } else if (timed_out || too_large || capture_failed || interrupted) {
        /* The scoped metadata child owns its process group; descendants may
         * have inherited stdout, even when the leader has already exited. */
        if (control!=NULL) (void)kill(-child,SIGKILL);
        if (!child_done) {
            (void)kill(child,SIGKILL);
            while (waitpid(child,&child_status,0)<0 && errno==EINTR) {}
        }
        child_done = true;
    } else if (!child_done) {
        while (waitpid(child, &child_status, 0) < 0 && errno == EINTR) {}
        child_done = true;
    }
    if (close(output_pipe[0])!=0&&flat)capture_failed=true;
    if (actions_initialized) posix_spawn_file_actions_destroy(&actions);
    if (interrupted) { source_buffer_clear(&captured); return false; }
    if (flat) {
        if (capture_failed) {
            source_buffer_clear(&captured);
            vr_error_set(error,VR_ERROR_INTERNAL,"YouTube flat process capture or cleanup uncertain");
            return false;
        }
        flat->failed=timed_out||too_large;
    }
    if (timed_out) {
        source_buffer_clear(&captured);
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "%s", control!=NULL && pipe_done?"yt-dlp metadata process did not exit":timeout_message);
        return false;
    }
    if (too_large) {
        source_buffer_clear(&captured);
        vr_error_set(error, size_code, "%s", size_message);
        return false;
    }
    if (capture_failed || !WIFEXITED(child_status)) {
        source_buffer_clear(&captured);
        if (!capture_failed && control!=NULL) {
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"yt-dlp failed to extract metadata");return false;
        }
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to read YouTube source resolver output");
        return false;
    }
    *exit_code = WEXITSTATUS(child_status);
    *output = captured.data == NULL ? strdup("") : captured.data;
    *output_length = captured.length;
    if (*output == NULL) {
        source_buffer_clear(&captured);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate YouTube source resolver output");
        return false;
    }
    captured.data = NULL;
    return true;
}

static bool run_source_process(vr_source_args *arguments,size_t output_limit,double timeout_seconds,
        const char *timeout_message,vr_error_code size_code,const char *size_message,
        char **output,size_t *output_length,int *exit_code,vr_error *error) {
    return run_source_process_controlled(arguments,output_limit,timeout_seconds,timeout_message,
        size_code,size_message,output,output_length,exit_code,NULL,NULL,error);
}

static bool ensure_private_cookie_directory(const vr_config *config,
                                            char **directory,
                                            vr_error *error) {
    struct stat status;
    size_t root_length;
    char *path;
    int length;
    *directory = NULL;
    if (config->storage_root == NULL || config->storage_root[0] == '\0') {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                     "secure cookies require a configured storage root");
        return false;
    }
    root_length = strlen(config->storage_root);
    if (root_length > SIZE_MAX - sizeof("/.videoroll-private")) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube cookie directory path is too long");
        return false;
    }
    path = malloc(root_length + sizeof("/.videoroll-private"));
    if (path == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube cookie directory");
        return false;
    }
    length = snprintf(path, root_length + sizeof("/.videoroll-private"),
                      "%s/.videoroll-private", config->storage_root);
    if (length < 0 || (size_t)length >= root_length + sizeof("/.videoroll-private")) {
        free(path);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube cookie directory path is too long");
        return false;
    }
    bool created_or_raced=false;
    if (lstat(path,&status)!=0) {
        int cause=errno;
        if (cause!=ENOENT) {
            free(path);
            vr_error_set_io(error,VR_ERROR_INVALID_ARGUMENT,cause,
                            "unable to inspect secure YouTube cookie directory");
            return false;
        }
        if (mkdir(path,0700)!=0 && errno!=EEXIST) {
            cause=errno;
            free(path);
            vr_error_set_io(error,VR_ERROR_INVALID_ARGUMENT,cause,
                            "unable to create secure YouTube cookie directory");
            return false;
        }
        created_or_raced=true;
        if (lstat(path,&status)!=0) {
            cause=errno;
            free(path);
            vr_error_set_io(error,VR_ERROR_INVALID_ARGUMENT,cause,
                            "unable to inspect secure YouTube cookie directory");
            return false;
        }
    }
    const bool real_directory=S_ISDIR(status.st_mode) && !S_ISLNK(status.st_mode);
    if (!real_directory || (status.st_mode&077U)!=0U) {
        free(path);
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,created_or_raced?"unsafe cookie directory":
                     !real_directory?"cookie directory must not be a symlink":
                                     "private cookie directory is not mode 0700");
        return false;
    }
    *directory = path;
    return true;
}

static bool write_temporary_cookie_file(const vr_config *config,
                                        const char *cookies, size_t cookies_length,
                                        char **path, vr_error *error) {
    char *directory = NULL;
    char *template = NULL;
    size_t directory_length;
    int descriptor = -1;
    size_t written = 0U;
    bool succeeded = false;
    bool owns_file = false;
    *path = NULL;
    if (!ensure_private_cookie_directory(config, &directory, error)) return false;
    directory_length = strlen(directory);
    if (directory_length > SIZE_MAX - sizeof("/yt-source-XXXXXX")) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube cookie path is too long");
        goto done;
    }
    template = malloc(directory_length + sizeof("/yt-source-XXXXXX"));
    if (template == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube cookie path");
        goto done;
    }
    (void)snprintf(template, directory_length + sizeof("/yt-source-XXXXXX"),
                   "%s/yt-source-XXXXXX", directory);
    /* mkostemp creates an exclusive owner-only file and atomically sets
     * close-on-exec: a simultaneous child must not inherit the cookie fd.
     * On failure the modified template does not establish file ownership. */
    descriptor=mkostemp(template,O_CLOEXEC);
    if (descriptor<0) {
        vr_error_set_io(error,VR_ERROR_INVALID_ARGUMENT,errno,
                        "unable to create secure YouTube cookie file");
        goto done;
    }
    owns_file=true;
    if (fchmod(descriptor,0600)!=0) {
        vr_error_set_io(error,VR_ERROR_INVALID_ARGUMENT,errno,
                        "unable to create secure YouTube cookie file");
        goto done;
    }
    while (written < cookies_length) {
        ssize_t amount = write(descriptor, cookies + written, cookies_length - written);
        if (amount > 0) written += (size_t)amount;
        else if (amount < 0 && errno == EINTR) continue;
        else {
            if (amount<0) vr_error_set_io(error,VR_ERROR_INTERNAL,errno,
                                         "unable to write temporary YouTube cookie file");
            else vr_error_set(error,VR_ERROR_INTERNAL,"unable to write temporary YouTube cookie file");
            goto done;
        }
    }
    if (fsync(descriptor)!=0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"unable to sync temporary YouTube cookie file");
        goto done;
    }
    if (close(descriptor)!=0) {
        const int cause=errno;
        descriptor=-1; /* Linux close may already have released this fd. */
        vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"unable to close temporary YouTube cookie file");
        goto done;
    }
    descriptor = -1;
    *path = template;
    template = NULL;
    succeeded = true;
done:
    if (descriptor >= 0) close(descriptor);
    if (template != NULL) {
        if (owns_file) (void)unlink(template);
        free(template);
    }
    free(directory);
    return succeeded;
}

static bool is_regular_file(const char *path) {
    struct stat status;
    return path != NULL && stat(path, &status) == 0 && S_ISREG(status.st_mode);
}

static bool resolver_cookie_path(const vr_config *config, bool cookies_enabled,
                                 const char *cookies, size_t cookies_length,
                                 char **cookie_path, char **temporary_path,
                                 vr_error *error) {
    *cookie_path = NULL;
    *temporary_path = NULL;
    if (config->youtube_cookie_file != NULL &&
        (!cookies_enabled || is_regular_file(config->youtube_cookie_file))) {
        *cookie_path = strdup(config->youtube_cookie_file);
        if (*cookie_path == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy configured YouTube cookie path");
            return false;
        }
        return true;
    }
    if (cookies_enabled && cookies != NULL && cookies_length != 0U) {
        if (!write_temporary_cookie_file(config, cookies, cookies_length,
                                         temporary_path, error)) return false;
        *cookie_path = strdup(*temporary_path);
        if (*cookie_path == NULL) {
            (void)unlink(*temporary_path);
            free(*temporary_path);
            *temporary_path = NULL;
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to copy temporary YouTube cookie path");
            return false;
        }
    }
    return true;
}

typedef struct {
    char tail[16385];
    size_t length;
} vr_download_diagnostic_tail;

typedef struct {
    double last_record;
    double last_useful;
    double throughput_start;
    int64_t useful_bytes;
    int64_t throughput_bytes;
    bool saw_progress;
    bool transfer_finished;
    bool has_last_progress;
    vr_download_progress last_progress;
} vr_download_attempt_progress;

static void download_diagnostic_append(vr_download_diagnostic_tail *tail,
                                       const char *bytes, size_t length) {
    const size_t capacity = sizeof(tail->tail) - 1U;
    /* The only caller appends one read quantum. Keep the newest bytes. */
    _Static_assert(VR_DOWNLOAD_READ_QUANTUM < sizeof(tail->tail), "diagnostic chunk too large");
    if (length > VR_DOWNLOAD_READ_QUANTUM) return;
    if (tail->length > capacity - length) {
        size_t keep = capacity - length;
        memmove(tail->tail, tail->tail + tail->length - keep, keep);
        tail->length = keep;
    }
    memcpy(tail->tail + tail->length, bytes, length);
    tail->length += length;
    tail->tail[tail->length] = '\0';
}

static vr_download_failure_kind download_diagnostic_classify(
    const vr_download_diagnostic_tail *tail) {
    const char *text = tail->tail;
    if (strcasestr(text, "no space left") != NULL ||
        strcasestr(text, "read-only file system") != NULL ||
        strcasestr(text, "disk quota exceeded") != NULL ||
        strcasestr(text, "permission denied") != NULL)
        return VR_DOWNLOAD_FAILURE_DISK;
    if (strcasestr(text, "members-only content") != NULL ||
        strcasestr(text, "members-only video") != NULL ||
        strcasestr(text, "join this channel to get access") != NULL)
        return VR_DOWNLOAD_FAILURE_MEMBERS_ONLY;
    if (strcasestr(text, "sign in") != NULL ||
        strcasestr(text, "confirm you") != NULL ||
        strcasestr(text, "login required") != NULL ||
        strcasestr(text, "cookies are required") != NULL ||
        strcasestr(text, "http error 401") != NULL)
        return VR_DOWNLOAD_FAILURE_VERIFICATION;
    if (strcasestr(text, "http error 429") != NULL ||
        strcasestr(text, "too many requests") != NULL)
        return VR_DOWNLOAD_FAILURE_RATE_LIMITED;
    if (strcasestr(text, "requested format is not available") != NULL)
        return VR_DOWNLOAD_FAILURE_FORMAT_UNAVAILABLE;
    if (strcasestr(text, "timed out") != NULL ||
        strcasestr(text, "connection reset") != NULL ||
        strcasestr(text, "incomplete read") != NULL ||
        strcasestr(text, "network is unreachable") != NULL ||
        strcasestr(text, "unable to download") != NULL ||
        strcasestr(text, "temporary failure in name resolution") != NULL)
        return VR_DOWNLOAD_FAILURE_NETWORK;
    return VR_DOWNLOAD_FAILURE_OTHER;
}

/* LinesCodec decodes UTF-8 only after LF/EOF, so split multibyte
 * sequences are buffered; use the bounded ICU safe iterator, not C strings. */
static bool download_attempt_utf8_line(const char *line, size_t length) {
    if (length>VR_DOWNLOAD_OUTPUT_LINE_LIMIT) return false;
    int32_t offset=0;
    const int32_t limit=(int32_t)length;
    while (offset<limit) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)line,offset,limit,codepoint);
        if (codepoint<0) return false;
    }
    return true;
}

static void download_attempt_line_error(vr_error *error) {
    /* Never persist raw untrusted stdout, including malformed frames. */
    vr_error_set(error,VR_ERROR_UNAVAILABLE,
                 "yt-dlp exceeded bounded progress output line");
}

static bool download_attempt_record_line(
    vr_db_pool *database, const vr_download_job_lease *lease,
    vr_download_progress_reporter *reporter, const char *line, size_t length,
    vr_download_attempt_progress *state, bool live, vr_error *error) {
    vr_download_progress progress;
    bool has_progress = false;
    bool finished = false;
    if (length > 0U && line[length - 1U] == '\r') --length;
    if (!vr_download_progress_reporter_feed(reporter, line, length,
            &progress, &has_progress, &finished, error)) return false;
    if (!has_progress) return true;
    if (!live) {
        /* Original successful post-exit drain retains only the last frame;
         * do not make one synchronous DB write per diagnostic burst. */
        state->last_progress=progress;
        state->has_last_progress=true;
        return true;
    }
    double now = monotonic_seconds();
    if (!state->saw_progress) {
        state->saw_progress = true;
        state->throughput_start = now;
        state->throughput_bytes = progress.downloaded_bytes;
        state->last_useful = now;
    }
    if (progress.downloaded_bytes < state->useful_bytes && progress.percent == 0) {
        state->useful_bytes = 0;
        state->last_useful = now;
        state->throughput_start = now;
        state->throughput_bytes = progress.downloaded_bytes;
    }
    if (progress.downloaded_bytes - state->useful_bytes >= 65536 || finished) {
        state->useful_bytes = progress.downloaded_bytes;
        state->last_useful = now;
    }
    state->transfer_finished = finished && progress.percent >= 95;
    bool record = finished || now - state->last_record >= 0.5 ||
        !state->has_last_progress ||
        abs((int)progress.percent - (int)state->last_progress.percent) >= 5;
    if (record) {
        bool recorded = false;
        if (!vr_download_progress_record(database, lease->job_id,
                lease->lease_token, &progress, &recorded, error)) return false;
        if (!recorded) {
            vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost");
            return false;
        }
        state->last_record = now;
    }
    state->last_progress = progress;
    state->has_last_progress = true;
    return true;
}

static bool download_attempt_settings(vr_db_pool *database, bool *parallel,
                                      uint64_t *connections, vr_error *error) {
    static const char sql[] =
        "SELECT value_json::text FROM app_settings WHERE key='youtube.settings'";
    vr_db_result *result = NULL;
    *parallel = true;
    *connections = 8U;
    if (!vr_db_query_params(database, sql, 0, NULL, &result, error)) return false;
    if (vr_db_result_rows(result) > 1U || vr_db_result_columns(result) != 1U) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube download settings are invalid");
        return false;
    }
    if (vr_db_result_rows(result) == 1U) {
        const char *json = vr_db_result_value(result, 0U, 0U, NULL);
        vr_json_document *document = NULL;
        if (json == NULL || !vr_json_parse(json, strlen(json),
                VR_YOUTUBE_SOURCES_JSON_LIMIT, &document, error)) {
            vr_db_result_free(result);
            return false;
        }
        bool setting_parallel;
        if (vr_json_object_bool(document, "parallel_download_enabled",
                                &setting_parallel)) *parallel = setting_parallel;
        uint64_t setting_connections;
        if (vr_json_object_u64(document, "parallel_download_connections",
                               &setting_connections)) {
            *connections = setting_connections;
            if (*connections < 1U || *connections > 16U) {
                vr_json_document_free(document);
                vr_db_result_free(result);
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "parallel download connections must be 1-16");
                return false;
            }
        }
        vr_json_document_free(document);
    }
    vr_db_result_free(result);
    vr_error_clear(error);
    return true;
}

static bool download_attempt_build_args(
    vr_db_pool *database, const vr_config *config, const char *url,
    const char *output_template, const char *proxy, const char *cookie_path,
    bool compatibility, const char *fallback_clients, bool use_aria2,
    vr_source_args *arguments, vr_error *error) {
    static const char progress_template[] =
        "download:vr2p\t%(progress.{downloaded_bytes,total_bytes,total_bytes_estimate,speed,eta,status,filename,tmpfilename})j\t%(info.format_id)j\t%(info.requested_downloads.:.{filesize,filesize_approx})j";
    static const char before_template[] =
        "before_dl:vr2total\t%(requested_formats.:.{format_id,filesize,filesize_approx,tbr})j\t%(duration)j";
    bool parallel;
    uint64_t connections;
    char connection_text[16];
    const char *binary = config->download_binary == NULL
        ? "yt-dlp" : config->download_binary;
    if (!download_attempt_settings(database, &parallel, &connections, error)) return false;
    if (!source_args_add_cstr(arguments, binary, error) ||
        !source_args_add_cstr(arguments, "--ignore-config", error) ||
        !source_args_add_cstr(arguments, "--no-playlist", error) ||
        !source_args_add_cstr(arguments, "--continue", error) ||
        !source_args_add_cstr(arguments, "--no-overwrites", error) ||
        !source_args_add_cstr(arguments, "--newline", error) ||
        !source_args_add_cstr(arguments, "--progress", error) ||
        !source_args_add_cstr(arguments, "--progress-delta", error) ||
        !source_args_add_cstr(arguments, "1", error) ||
        !source_args_add_cstr(arguments, "--progress-template", error) ||
        !source_args_add_cstr(arguments, progress_template, error) ||
        !source_args_add_cstr(arguments, "--no-simulate", error) ||
        !source_args_add_cstr(arguments, "--print", error) ||
        !source_args_add_cstr(arguments, before_template, error) ||
        !add_transport_args(arguments, error)) return false;
    if (parallel) {
        (void)snprintf(connection_text, sizeof(connection_text), "%llu",
                       (unsigned long long)connections);
        if (!source_args_add_cstr(arguments, "--concurrent-fragments", error) ||
            !source_args_add_cstr(arguments, connection_text, error)) return false;
        if (use_aria2) {
            char downloader_args[96];
            (void)snprintf(downloader_args, sizeof(downloader_args),
                           "aria2c:-c -x %llu -s %llu -k 8M",
                           (unsigned long long)connections,
                           (unsigned long long)connections);
            if (!source_args_add_cstr(arguments, "--downloader", error) ||
                !source_args_add_cstr(arguments, "http,https:aria2c", error) ||
                !source_args_add_cstr(arguments, "--downloader-args", error) ||
                !source_args_add_cstr(arguments, downloader_args, error)) return false;
        }
    }
    if (!build_extractor_args(compatibility, fallback_clients, arguments, error)) return false;
    if (proxy != NULL && proxy[0] != '\0' &&
        (!source_args_add_cstr(arguments, "--proxy", error) ||
         !source_args_add_cstr(arguments, proxy, error))) return false;
    if (cookie_path != NULL && cookie_path[0] != '\0' &&
        (!source_args_add_cstr(arguments, "--cookies", error) ||
         !source_args_add_cstr(arguments, cookie_path, error))) return false;
    return source_args_add_cstr(arguments, "--write-info-json", error) &&
           source_args_add_cstr(arguments, "--merge-output-format", error) &&
           source_args_add_cstr(arguments, "mp4", error) &&
           source_args_add_cstr(arguments, "-o", error) &&
           source_args_add_cstr(arguments, output_template, error) &&
           source_args_add_cstr(arguments, "--", error) &&
           source_args_add_cstr(arguments, url, error);
}

/* Observe the exact direct child without reaping its group leader.
 * WNOWAIT retains its PID through pipe drain, so kill(-pid) cannot target
 * a process group whose numeric ID was freed and reused. This supervisor
 * is the sole waiter for this successful posix_spawn process. */
static int download_attempt_observe_child(pid_t child,siginfo_t *info) {
    if (child<=1) return EINVAL; /* never permit group signal -1 */
    int waited;
    do {
        memset(info,0,sizeof(*info));
        waited=waitid(P_PID,(id_t)child,info,WEXITED|WNOHANG|WNOWAIT);
    } while (waited<0 && errno==EINTR);
    if (waited<0) return errno;
    return info->si_pid==0 || info->si_pid==child?0:ECHILD;
}

static int download_attempt_reap_child(pid_t child,bool terminate,int *status) {
    siginfo_t info;
    int cause=download_attempt_observe_child(child,&info);
    if (cause!=0) return cause; /* Not proven ours: never send signals. */
    if (terminate) {
        /* On cancellation/cutoff the retained direct child owns this
         * process group. Signal before the one destructive waitpid. */
        int group_result=kill(-child,SIGKILL);
        if (info.si_pid==0 && kill(child,SIGKILL)!=0 && errno!=ESRCH && group_result!=0)
            return errno;
    } else if (info.si_pid==0) {
        return EBUSY;
    }
    pid_t reaped;
    do reaped=waitpid(child,status,0); while (reaped<0 && errno==EINTR);
    return reaped==child?0:reaped<0?errno:ECHILD;
}

static bool youtube_download_attempt_internal(
    vr_db_pool *database, const vr_config *config,
    const vr_download_job_lease *lease, const char *url,
    const char *output_template, const char *fallback_clients,
    bool use_aria2, vr_download_failure_kind *failure, bool *suspended, vr_error *error) {
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    pid_t child = -1;
    int child_status = 0;
    bool child_done = false; /* exit observed, leader not reaped */
    bool drain_timed_out = false;
    bool stdout_open = false;
    bool stderr_open = false;
    bool actions_ready = false;
    bool attributes_ready = false;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    vr_source_args arguments = {0};
    vr_download_progress_reporter *reporter = NULL;
    vr_download_attempt_progress progress_state = {0};
    vr_download_diagnostic_tail diagnostic = {0};
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    char *cookie_path = NULL;
    char *temporary_cookie_path = NULL;
    bool cookies_enabled = false;
    bool compatibility = false;
    bool succeeded = false;
    bool force_stop = false;
    char line[VR_DOWNLOAD_OUTPUT_LINE_LIMIT];
    size_t line_length = 0U;
    char pending_stdout[VR_DOWNLOAD_READ_QUANTUM];
    char diagnostic_chunk[VR_DOWNLOAD_READ_QUANTUM];
    size_t pending_start=0U,pending_end=0U;
    double next_heartbeat;
    double next_pause_poll;
    double drain_deadline = 0.0;

    if (failure != NULL) *failure = VR_DOWNLOAD_FAILURE_NONE;
    if (database == NULL || config == NULL || lease == NULL || url == NULL ||
        output_template == NULL || failure == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube download attempt arguments are incomplete");
        return false;
    }
    vr_error_clear(error);
    if (!vr_youtube_video_id_from_url(url, (char[12]){0}, error) ||
        !vr_settings_youtube_runtime_input_json(config, database,
            &cookies, &cookies_length, &proxy, &proxy_length,
            &cookies_enabled, &compatibility, error) ||
        !resolver_cookie_path(config, cookies_enabled, cookies, cookies_length,
            &cookie_path, &temporary_cookie_path, error) ||
        !download_attempt_build_args(database, config, url, output_template,
            proxy, cookie_path, compatibility, fallback_clients, use_aria2,
            &arguments, error) ||
        !vr_download_progress_reporter_create(&reporter, error)) goto done;
    (void)proxy_length;
    /* Linux pipe2 closes the race between pipe() and F_SETFD when API/
     * worker threads concurrently spawn. Only the parent's readers are
     * nonblocking; the downloader retains blocking stdout/stderr writes. */
    if (pipe2(stdout_pipe,O_CLOEXEC) != 0 || pipe2(stderr_pipe,O_CLOEXEC) != 0) {
        vr_error_set_io(error,VR_ERROR_UNAVAILABLE,errno,
                        "unable to start yt-dlp download process");
        goto done;
    }
    int spawn_error=0;
    for (size_t i=0U;i<2U;++i) {
        const int reader=i==0U?stdout_pipe[0]:stderr_pipe[0];
        const int flags=fcntl(reader,F_GETFL,0);
        if (flags<0 || fcntl(reader,F_SETFL,flags|O_NONBLOCK)<0) {
            spawn_error=errno;
            break;
        }
    }
    if (spawn_error==0) spawn_error=posix_spawn_file_actions_init(&actions);
    if (spawn_error!=0) {
        vr_error_set_io(error,VR_ERROR_UNAVAILABLE,spawn_error,
                        "unable to configure yt-dlp process pipes");
        goto done;
    }
    actions_ready = true;
    spawn_error = posix_spawn_file_actions_adddup2(&actions, stdout_pipe[1], STDOUT_FILENO);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_adddup2(&actions, stderr_pipe[1], STDERR_FILENO);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_addclose(&actions, stdout_pipe[0]);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_addclose(&actions, stderr_pipe[0]);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_addclose(&actions, stdout_pipe[1]);
    if (spawn_error == 0) spawn_error = posix_spawn_file_actions_addclose(&actions, stderr_pipe[1]);
    if (spawn_error==0) spawn_error=posix_spawnattr_init(&attributes);
    if (spawn_error != 0) {
        vr_error_set_io(error,VR_ERROR_UNAVAILABLE,spawn_error,
                        "unable to configure yt-dlp process isolation");
        goto done;
    }
    attributes_ready = true;
    spawn_error=posix_spawnattr_setflags(&attributes,POSIX_SPAWN_SETPGROUP);
    if (spawn_error==0) spawn_error=posix_spawnattr_setpgroup(&attributes,0);
    if (spawn_error != 0) {
        vr_error_set_io(error,VR_ERROR_UNAVAILABLE,spawn_error,
                        "unable to isolate yt-dlp process group");
        goto done;
    }
    /* POSIX returns the error number directly; errno is not the result.
     * The output PID is unspecified on failure. Adopt it only on success. */
    pid_t spawned=-1;
    spawn_error = posix_spawnp(&spawned, arguments.items[0], &actions, &attributes,
                               arguments.items, environ);
    if (spawn_error != 0) {
        vr_error_set_io(error,VR_ERROR_UNAVAILABLE,spawn_error,
                        "unable to start yt-dlp download process");
        goto done;
    }
    child=spawned;
    close(stdout_pipe[1]);
    stdout_pipe[1] = -1;
    close(stderr_pipe[1]);
    stderr_pipe[1] = -1;
    stdout_open = true;
    stderr_open = true;
    next_heartbeat = monotonic_seconds() + 30.0;
    next_pause_poll = monotonic_seconds();

    while (!(child_done && !stdout_open && !stderr_open)) {
        struct pollfd descriptors[2];
        nfds_t descriptor_count = 0U;
        if (stdout_open) {
            descriptors[descriptor_count].fd = stdout_pipe[0];
            descriptors[descriptor_count].events = POLLIN | POLLHUP;
            descriptors[descriptor_count].revents = 0;
            ++descriptor_count;
        }
        if (stderr_open) {
            descriptors[descriptor_count].fd = stderr_pipe[0];
            descriptors[descriptor_count].events = POLLIN | POLLHUP;
            descriptors[descriptor_count].revents = 0;
            ++descriptor_count;
        }
        /* A ready pipe can remain readable indefinitely. One bounded read
         * per fd and a bounded number of stdout frames per cycle allow pause,
         * lease heartbeat, waitpid and post-exit drain deadlines to run even
         * when both producers flood continuously. Keep unconsumed frame bytes
         * locally and never wait in poll for already-buffered data. */
        int poll_timeout=stdout_open && pending_start<pending_end?0:500;
        if (child_done) {
            double remaining=(drain_deadline-monotonic_seconds())*1000.0;
            if (remaining<=0.0) {drain_timed_out=true;break;}
            if (remaining<(double)poll_timeout) poll_timeout=(int)ceil(remaining);
        }
        int poll_status = poll(descriptors, descriptor_count, poll_timeout);
        if (poll_status < 0 && errno != EINTR) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "yt-dlp output polling failed");
            force_stop = true;
            break;
        }
        for (nfds_t index = 0U; index < descriptor_count; ++index) {
            bool is_stdout = descriptors[index].fd == stdout_pipe[0];
            bool buffered=is_stdout && pending_start<pending_end;
            if (!buffered && (descriptors[index].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) continue;
            if (!buffered) {
                char *bytes=is_stdout?pending_stdout:diagnostic_chunk;
                ssize_t count=read(descriptors[index].fd,bytes,VR_DOWNLOAD_READ_QUANTUM);
                /* No spin on EINTR or EAGAIN: return to the control cycle. */
                if (count<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
                if (count<0) {
                    if (is_stdout) {
                        if (!child_done) {
                            download_attempt_line_error(error);
                            force_stop=true;
                        }
                        stdout_open=false;
                        close(stdout_pipe[0]);stdout_pipe[0]=-1;
                        line_length=0U;pending_start=pending_end=0U;
                    } else {
                        stderr_open=false;
                        close(stderr_pipe[0]);stderr_pipe[0]=-1;
                    }
                    if (force_stop) break;
                    continue;
                }
                if (count==0) {
                    if (is_stdout) {
                        /* Only actual EOF completes a nonterminated frame. */
                        if (line_length>0U) {
                            if (!download_attempt_utf8_line(line,line_length)) {
                                if (!child_done) {
                                    download_attempt_line_error(error);
                                    force_stop=true;
                                }
                            } else if (!download_attempt_record_line(database,lease,reporter,
                                       line,line_length,&progress_state,!child_done,error)) force_stop=true;
                        }
                        line_length=0U;pending_start=pending_end=0U;
                        stdout_open=false;
                        close(stdout_pipe[0]);stdout_pipe[0]=-1;
                    } else {
                        stderr_open=false;
                        close(stderr_pipe[0]);stderr_pipe[0]=-1;
                    }
                    if (force_stop) break;
                    continue;
                }
                if (!is_stdout) {
                    download_diagnostic_append(&diagnostic,bytes,(size_t)count);
                    continue;
                }
                pending_start=0U;
                pending_end=(size_t)count;
            }
            unsigned frames=0U;
            while (pending_start<pending_end && frames<VR_DOWNLOAD_FRAME_QUANTUM) {
                char byte=pending_stdout[pending_start++];
                if (byte=='\n') {
                    ++frames;
                    if (!download_attempt_utf8_line(line,line_length)) {
                        if (!child_done) {
                            download_attempt_line_error(error);
                            force_stop=true;
                        } else {
                            stdout_open=false;
                            close(stdout_pipe[0]);stdout_pipe[0]=-1;
                            line_length=0U;
                        }
                        break;
                    }
                    if (!download_attempt_record_line(database,lease,reporter,
                            line,line_length,&progress_state,!child_done,error)) {
                        force_stop=true;
                        break;
                    }
                    line_length=0U;
                } else if (line_length<sizeof(line)) {
                    line[line_length++]=byte;
                } else {
                    if (!child_done) {
                        download_attempt_line_error(error);
                        force_stop=true;
                    } else {
                        stdout_open=false;
                        close(stdout_pipe[0]);stdout_pipe[0]=-1;
                        line_length=0U;
                    }
                    break;
                }
            }
            if (pending_start==pending_end || !stdout_open) pending_start=pending_end=0U;
            if (force_stop) break;
        }
        if (force_stop) break;
        double now = monotonic_seconds();
        if (suspended != NULL && now >= next_pause_poll) {
            if (!vr_download_queue_paused(database,suspended,error) || *suspended) {
                if (*suspended) vr_error_set(error,VR_ERROR_CONFLICT,"global queue paused");
                force_stop = true;
                break;
            }
            next_pause_poll = now + 5.0;
        }
        if (now >= next_heartbeat) {
            bool held = false;
            unsigned int lease_seconds = config->job_lease_seconds;
            if (lease_seconds < 30U) lease_seconds = 30U;
            if (lease_seconds > 3600U) lease_seconds = 3600U;
            if (!vr_download_lease_heartbeat(database, lease->job_id,
                    lease->lease_token, lease_seconds, &held, error) || !held) {
                if (error->code == VR_ERROR_NONE)
                    vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost");
                force_stop = true;
                break;
            }
            next_heartbeat = now + 30.0;
        }
        if (!child_done && progress_state.saw_progress && !progress_state.transfer_finished) {
            bool stalled = now - progress_state.last_useful >= 120.0;
            bool slow = false;
            if (progress_state.has_last_progress &&
                progress_state.last_progress.has_total_bytes &&
                now - progress_state.throughput_start >= 180.0) {
                int64_t remaining = progress_state.last_progress.total_bytes -
                                    progress_state.last_progress.downloaded_bytes;
                double elapsed = now - progress_state.throughput_start;
                double throughput = elapsed > 0.0
                    ? (double)(progress_state.last_progress.downloaded_bytes -
                               progress_state.throughput_bytes) / elapsed : 0.0;
                slow = remaining > 1048576 && throughput < 32768.0;
                progress_state.throughput_start = now;
                progress_state.throughput_bytes =
                    progress_state.last_progress.downloaded_bytes;
            }
            if (stalled || slow) {
                *failure = VR_DOWNLOAD_FAILURE_STALLED;
                force_stop = true;
                break;
            }
        }
        if (!child_done) {
            siginfo_t info;
            int cause=download_attempt_observe_child(child,&info);
            if (cause!=0) {
                vr_error_set_io(error,VR_ERROR_UNAVAILABLE,cause,"unable to wait for yt-dlp");
                if (cause==ECHILD) child=-1; /* ownership no longer verified */
                force_stop=true;
                break;
            }
            if (info.si_pid==child) {
                child_done=true;
                drain_deadline=monotonic_seconds()+2.0;
                const bool child_success=info.si_code==CLD_EXITED && info.si_status==0;
                /* Rust drains only diagnostics once known failed; already
                 * received live progress is retained. */
                if (!child_success && stdout_open) {
                    stdout_open=false;
                    close(stdout_pipe[0]);stdout_pipe[0]=-1;
                    line_length=0U;pending_start=pending_end=0U;
                } else if (child_success && stderr_open) {
                    /* Successful original waits drain progress only. */
                    stderr_open=false;
                    close(stderr_pipe[0]);stderr_pipe[0]=-1;
                }
            }
        } else if (monotonic_seconds() >= drain_deadline) {
            drain_timed_out=stdout_open || stderr_open;
            if (stdout_open) {
                stdout_open = false;
                close(stdout_pipe[0]);
                stdout_pipe[0] = -1;
            }
            if (stderr_open) {
                stderr_open = false;
                close(stderr_pipe[0]);
                stderr_pipe[0] = -1;
            }
        }
    }
    if (child>0) {
        /* Cutoff cleanup is deliberately stronger than Rust's pipe drop:
         * stop descendants holding a pipe using the still-owned group,
         * without changing the already-exited leader's status. */
        int cause=download_attempt_reap_child(child,force_stop||drain_timed_out,&child_status);
        child=-1; /* never signal a numeric PID after attempting final reap */
        if (cause!=0) {
            if (!force_stop || *failure==VR_DOWNLOAD_FAILURE_STALLED)
                vr_error_set_io(error,VR_ERROR_UNAVAILABLE,cause,"unable to wait for yt-dlp");
            *failure=VR_DOWNLOAD_FAILURE_NONE;
            force_stop=true;
        }
    }
    if (force_stop) {
        /* Stalled transfers are classified attempt failures, not supervisor
         * errors; the original backend policy retries them with partials. */
        succeeded = *failure == VR_DOWNLOAD_FAILURE_STALLED;
        goto done;
    }
    /* Do not turn a descendant-held pipe timeout into EOF. A trailing
     * unterminated frame is emitted only by an observed read()==0. */
    if (child_status != 0 && !WIFEXITED(child_status)) {
        *failure = VR_DOWNLOAD_FAILURE_OTHER;
    } else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
        *failure = download_diagnostic_classify(&diagnostic);
    } else {
        if (progress_state.has_last_progress) {
            bool recorded = false;
            if (!vr_download_progress_record(database, lease->job_id,
                    lease->lease_token, &progress_state.last_progress,
                    &recorded, error)) goto done;
            if (!recorded) {
                vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost");
                goto done;
            }
        }
        *failure = VR_DOWNLOAD_FAILURE_NONE;
    }
    succeeded = true;
done:
    /* All post-spawn paths pass through the exact owned-child reap above.
     * An early setup failure has no child to signal. */
    if (stdout_pipe[0] >= 0) close(stdout_pipe[0]);
    if (stdout_pipe[1] >= 0) close(stdout_pipe[1]);
    if (stderr_pipe[0] >= 0) close(stderr_pipe[0]);
    if (stderr_pipe[1] >= 0) close(stderr_pipe[1]);
    if (attributes_ready) posix_spawnattr_destroy(&attributes);
    if (actions_ready) posix_spawn_file_actions_destroy(&actions);
    vr_download_progress_reporter_free(reporter);
    source_args_clear(&arguments);
    if (temporary_cookie_path != NULL) (void)unlink(temporary_cookie_path);
    free(temporary_cookie_path);
    free(cookie_path);
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    if (succeeded) vr_error_clear(error);
    return succeeded;
}

bool vr_youtube_download_attempt(vr_db_pool *database, const vr_config *config,
                                 const vr_download_job_lease *lease,
                                 const char *url, const char *output_template,
                                 vr_download_failure_kind *failure,
                                 vr_error *error) {
    return youtube_download_attempt_internal(database, config, lease, url,
        output_template, NULL, false, failure, NULL, error);
}

typedef enum {
    DOWNLOAD_BACKEND_PARALLEL,
    DOWNLOAD_BACKEND_NATIVE,
    DOWNLOAD_BACKEND_TV_ANDROID_WEB,
    DOWNLOAD_BACKEND_ANDROID_WEB
} vr_download_backend;

static const char *download_backend_directory(vr_download_backend backend) {
    switch (backend) {
        case DOWNLOAD_BACKEND_PARALLEL: return "parallel";
        case DOWNLOAD_BACKEND_NATIVE: return "native";
        case DOWNLOAD_BACKEND_TV_ANDROID_WEB: return "native-tv-android-web";
        case DOWNLOAD_BACKEND_ANDROID_WEB: return "native-android-web";
    }
    return "native";
}

static const char *download_failure_label(vr_download_failure_kind failure) {
    switch (failure) {
        case VR_DOWNLOAD_FAILURE_FORMAT_UNAVAILABLE: return "requested format is not available";
        case VR_DOWNLOAD_FAILURE_MEMBERS_ONLY: return "YouTube members-only content requires channel membership";
        case VR_DOWNLOAD_FAILURE_VERIFICATION: return "authentication or bot verification required";
        case VR_DOWNLOAD_FAILURE_RATE_LIMITED: return "upstream rate limited";
        case VR_DOWNLOAD_FAILURE_NETWORK: return "network or incomplete transfer";
        case VR_DOWNLOAD_FAILURE_STALLED: return "download transfer stalled or persistently slow";
        case VR_DOWNLOAD_FAILURE_DISK: return "local storage write failed";
        case VR_DOWNLOAD_FAILURE_OTHER: return "unclassified extractor failure";
        case VR_DOWNLOAD_FAILURE_NONE: return "download completed";
    }
    return "unclassified extractor failure";
}

static bool downloader_command_succeeds(const char *binary, double timeout_seconds) {
    vr_source_args arguments = {0};
    vr_error local_error;
    char *output = NULL;
    size_t output_length = 0U;
    int exit_code = -1;
    bool succeeded = false;
    if (binary == NULL || binary[0] == '\0') return false;
    if (!source_args_add_cstr(&arguments, binary, &local_error) ||
        !source_args_add_cstr(&arguments, "--version", &local_error)) goto done;
    if (run_source_process(&arguments, 4096U, timeout_seconds,
            "downloader version check timed out", VR_ERROR_UNAVAILABLE,
            "downloader version check failed", &output, &output_length,
            &exit_code, &local_error)) succeeded = exit_code == 0;
done:
    free(output);
    source_args_clear(&arguments);
    return succeeded;
}

static bool yt_dlp_supports_aria2(const char *binary) {
    vr_source_args arguments = {0};
    vr_error local_error;
    char *output = NULL;
    size_t output_length = 0U;
    int exit_code = -1;
    unsigned int year = 0U;
    unsigned int month = 0U;
    unsigned int day = 0U;
    char extra = '\0';
    bool supported = false;
    if (binary == NULL || binary[0] == '\0' ||
        !source_args_add_cstr(&arguments, binary, &local_error) ||
        !source_args_add_cstr(&arguments, "--version", &local_error)) goto done;
    if (!run_source_process(&arguments, 4096U, 6.0,
            "yt-dlp version check timed out", VR_ERROR_UNAVAILABLE,
            "yt-dlp version check failed", &output, &output_length,
            &exit_code, &local_error) || exit_code != 0 || output_length == 0U) goto done;
    if (sscanf(output, "%u.%u.%u%c", &year, &month, &day, &extra) >= 3 &&
        year <= UINT16_MAX && month <= UINT16_MAX && day <= UINT16_MAX &&
        (extra == '\0' || extra == '.' || extra == '\n' || extra == '\r' ||
         extra == ' ' || extra == '\t')) {
        supported = year > 2026U ||
            (year == 2026U && (month > 6U || (month == 6U && day >= 9U)));
    }
done:
    free(output);
    source_args_clear(&arguments);
    return supported;
}

static bool proxy_is_socks(const char *proxy) {
    if (proxy == NULL) return false;
    return strncasecmp(proxy, "socks5:", 7U) == 0 ||
        strncasecmp(proxy, "socks5h:", 8U) == 0 ||
        strncasecmp(proxy, "socks4:", 7U) == 0 ||
        strncasecmp(proxy, "socks4a:", 8U) == 0;
}

static bool completed_source_find(vr_db_pool *database, const vr_config *config,
                                  const vr_download_job_lease *lease, bool *suspended,
                                  const char *backend_key, bool *found,
                                  char **storage_key, uint64_t *size_bytes,
                                  int64_t *duration_ms, vr_error *error) {
    static const char *const extensions[] = {"mp4", "mkv", "webm", "mov"};
    bool okay = false;
    *found = false;
    *storage_key = NULL;
    *size_bytes = 0U;
    *duration_ms = 0;
    for (size_t index = 0U; index < sizeof(extensions) / sizeof(extensions[0]); ++index) {
        /* Rust accepts case-insensitive extensions but requires stem "source".
         * Enumerate the bounded alphabetic variants without traversing other
         * user-controlled filenames. Digits are never duplicated. */
        size_t letters=0U;
        const char *ext=extensions[index];
        for (size_t i=0;ext[i];++i) if (ext[i]>='a'&&ext[i]<='z') ++letters;
        for (unsigned int mask=0U;mask<(1U<<letters);++mask) {
            char spelling[5];
            unsigned int bit=0U;
            size_t i=0;
            for (;ext[i];++i) {
                spelling[i]=ext[i];
                if (ext[i]>='a'&&ext[i]<='z') {
                    if (mask&(1U<<bit)) spelling[i]=(char)(ext[i]-'a'+'A');
                    ++bit;
                }
            }
            spelling[i]='\0';
            char candidate[1025];
            int written = snprintf(candidate, sizeof(candidate), "%s/source.%s",
                                   backend_key, spelling);
            uint64_t opened_size = 0U;
            int descriptor;
            int64_t probed_duration = 0;
            if (written < 0 || (size_t)written >= sizeof(candidate)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "download storage path is too long");
                goto done;
            }
            descriptor = vr_storage_open_file(config->storage_root, candidate,
                                              &opened_size, error);
            if (descriptor < 0) {
                if (error->code == VR_ERROR_NOT_FOUND) {
                    vr_error_clear(error);
                    continue;
                }
                goto done;
            }
            if (opened_size == 0U) {
                (void)close(descriptor);
                continue;
            }
            bool probed = suspended
                ? vr_download_probe_duration_worker(database,config,lease,suspended,descriptor,&probed_duration,error)
                : vr_download_probe_duration(config->ffprobe_binary,descriptor,&probed_duration,error);
            if (!probed) {
                (void)close(descriptor);
                if (suspended && error->code != VR_ERROR_UNAVAILABLE) goto done;
                /* Rust treats unprobeable/partial files as unfinished candidates. */
                vr_error_clear(error);
                continue;
            }
            (void)close(descriptor);
            if (*found) {
                vr_error_set(error, VR_ERROR_CONFLICT,
                             "multiple completed source formats require reconciliation");
                goto done;
            }
            *storage_key = strdup(candidate);
            if (*storage_key == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to copy completed download path");
                goto done;
            }
            *found = true;
            *size_bytes = opened_size;
            *duration_ms = probed_duration;
        }
    }
    okay = true;
done:
    if (!okay) {
        free(*storage_key);
        *storage_key = NULL;
        *found = false;
        *size_bytes = 0U;
        *duration_ms = 0;
    }
    return okay;
}

/* Probe just the root-level completed media, before checking any backend. */
bool vr_youtube_download_find_root_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *directory_key,
        char **storage_key,uint64_t *size_bytes,int64_t *duration_ms,vr_error *error) {
    bool found=false;
    return completed_source_find(database,config,lease,suspended,directory_key,&found,
                                 storage_key,size_bytes,duration_ms,error);
}

/* Reuse the same backend discovery for both ordinary historical restoration
 * and normal acquisition. A missing checkpoint is success with NULL key. */
bool vr_youtube_download_find_backend_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *directory_key,
        char **storage_key,uint64_t *size_bytes,int64_t *duration_ms,vr_error *error) {
    static const char *const backend_names[]={"parallel","native","native-tv-android-web","native-android-web"};
    *storage_key=NULL;*size_bytes=0;*duration_ms=0;
    for (size_t i=0;i<sizeof(backend_names)/sizeof(backend_names[0]);++i) {
        char key[1025];char *candidate=NULL;bool found=false;
        uint64_t n=0;int64_t ms=0;
        int count=snprintf(key,sizeof(key),"%s/%s",directory_key,backend_names[i]);
        if (count<0 || (size_t)count>=sizeof(key)) {
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"download storage path is too long");goto fail;
        }
        if (!completed_source_find(database,config,lease,suspended,key,&found,&candidate,&n,&ms,error)) goto fail;
        if (!found) continue;
        if (*storage_key) {
            free(candidate);
            vr_error_set(error,VR_ERROR_CONFLICT,"multiple completed backend outputs require reconciliation");
            goto fail;
        }
        *storage_key=candidate;*size_bytes=n;*duration_ms=ms;
    }
    return true;
fail:
    free(*storage_key);*storage_key=NULL;*size_bytes=0;*duration_ms=0;
    return false;
}

static bool download_backend_fallback(vr_download_backend current,
                                      vr_download_failure_kind failure,
                                      bool compatibility,
                                      vr_download_backend *next) {
    if (current == DOWNLOAD_BACKEND_PARALLEL &&
        failure != VR_DOWNLOAD_FAILURE_DISK &&
        failure != VR_DOWNLOAD_FAILURE_MEMBERS_ONLY &&
        failure != VR_DOWNLOAD_FAILURE_VERIFICATION &&
        failure != VR_DOWNLOAD_FAILURE_RATE_LIMITED) {
        *next = DOWNLOAD_BACKEND_NATIVE;
        return true;
    }
    if (!compatibility && failure == VR_DOWNLOAD_FAILURE_FORMAT_UNAVAILABLE &&
        current == DOWNLOAD_BACKEND_NATIVE) {
        *next = DOWNLOAD_BACKEND_TV_ANDROID_WEB;
        return true;
    }
    if (!compatibility && failure == VR_DOWNLOAD_FAILURE_FORMAT_UNAVAILABLE &&
        current == DOWNLOAD_BACKEND_TV_ANDROID_WEB) {
        *next = DOWNLOAD_BACKEND_ANDROID_WEB;
        return true;
    }
    return false;
}

static bool youtube_download_run_internal(vr_db_pool *database, const vr_config *config,
                             const vr_download_job_lease *lease,
                             const char *url, const char *directory_key,
                             char **storage_key, uint64_t *size_bytes,
                             int64_t *duration_ms, bool *suspended, vr_error *error) {
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    bool cookies_enabled = false;
    bool compatibility = false;
    bool parallel_enabled = true;
    uint64_t connections = 8U;
    bool use_aria2 = false;
    bool succeeded = false;
    vr_download_backend backend = DOWNLOAD_BACKEND_NATIVE;
    bool retried_stall = false;

    if (storage_key != NULL) *storage_key = NULL;
    if (size_bytes != NULL) *size_bytes = 0U;
    if (duration_ms != NULL) *duration_ms = 0;
    if (suspended != NULL) *suspended = false;
    if (database == NULL || config == NULL || lease == NULL || url == NULL ||
        directory_key == NULL || storage_key == NULL || size_bytes == NULL ||
        duration_ms == NULL || error == NULL ||
        !vr_storage_key_valid(directory_key, strlen(directory_key))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube download run arguments are incomplete");
        return false;
    }
    vr_error_clear(error);
    if (!download_attempt_settings(database, &parallel_enabled,
                                   &connections, error) ||
        !vr_settings_youtube_runtime_input_json(config, database,
            &cookies, &cookies_length, &proxy, &proxy_length,
            &cookies_enabled, &compatibility, error)) goto done;
    vr_secret_compat_free(cookies, cookies_length);
    cookies = NULL;
    cookies_length = 0U;
    (void)proxy_length;
    if (parallel_enabled && !proxy_is_socks(proxy) &&
        yt_dlp_supports_aria2(config->download_binary) &&
        downloader_command_succeeds("aria2c", 4.0)) {
        use_aria2 = true;
        backend = DOWNLOAD_BACKEND_PARALLEL;
    }
    if (!vr_youtube_download_find_backend_worker(database,config,lease,suspended,directory_key,
            storage_key,size_bytes,duration_ms,error)) goto done;
    if (*storage_key) {succeeded=true;goto done;}

    for (;;) {
        if (suspended != NULL) {
            bool held = false;
            if (!vr_download_queue_paused(database,suspended,error)) goto done;
            if (*suspended) { vr_error_set(error,VR_ERROR_CONFLICT,"global queue paused"); goto done; }
            if (!vr_download_lease_heartbeat(database,lease->job_id,lease->lease_token,
                    config->job_lease_seconds,&held,error)) goto done;
            if (!held) { vr_error_set(error,VR_ERROR_CONFLICT,"download lease lost"); goto done; }
        }
        const char *backend_name = download_backend_directory(backend);
        char backend_key[1025];
        char *output_template = NULL;
        int written = snprintf(backend_key, sizeof(backend_key), "%s/%s",
                               directory_key, backend_name);
        if (written < 0 || (size_t)written >= sizeof(backend_key)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "download storage path is too long");
            goto done;
        }
        if (!vr_storage_create_directories(config->storage_root, backend_key,
                                           0700U, error)) goto done;
        bool found = false;
        if (!completed_source_find(database, config, lease, suspended, backend_key, &found, storage_key,
                size_bytes, duration_ms, error)) goto done;
        if (found) {
            succeeded = true;
            goto done;
        }
        size_t template_length = strlen(config->storage_root) + strlen(backend_key) + 32U;
        output_template = malloc(template_length);
        if (output_template == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to allocate download output path");
            goto done;
        }
        written = snprintf(output_template, template_length,
                           "%s/%s/source.%%(ext)s", config->storage_root,
                           backend_key);
        if (written < 0 || (size_t)written >= template_length) {
            free(output_template);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "download output path is too long");
            goto done;
        }
        const char *fallback_clients = backend == DOWNLOAD_BACKEND_TV_ANDROID_WEB
            ? "tv,android_sdkless,web"
            : backend == DOWNLOAD_BACKEND_ANDROID_WEB ? "android,web" : NULL;
        vr_download_failure_kind failure = VR_DOWNLOAD_FAILURE_NONE;
        bool attempted = youtube_download_attempt_internal(database, config, lease,
            url, output_template, fallback_clients,
            use_aria2 && backend == DOWNLOAD_BACKEND_PARALLEL,
            &failure, suspended, error);
        free(output_template);
        if (!attempted) goto done;
        if (failure == VR_DOWNLOAD_FAILURE_NONE) {
            if (!completed_source_find(database, config, lease, suspended, backend_key, &found, storage_key,
                    size_bytes, duration_ms, error)) goto done;
            if (!found) {
                vr_error_set(error, VR_ERROR_UNAVAILABLE,
                             "yt-dlp returned no valid completed media");
                goto done;
            }
            succeeded = true;
            goto done;
        }
        if (failure == VR_DOWNLOAD_FAILURE_STALLED && !retried_stall) {
            retried_stall = true;
            continue;
        }
        vr_download_backend next;
        if (download_backend_fallback(backend, failure, compatibility, &next)) {
            vr_download_progress reset = {0};
            bool recorded = false;
            if (!vr_download_progress_record(database, lease->job_id,
                    lease->lease_token, &reset, &recorded, error)) goto done;
            if (!recorded) {
                vr_error_set(error, VR_ERROR_CONFLICT, "download lease lost");
                goto done;
            }
            backend = next;
            retried_stall = false;
            continue;
        }
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "yt-dlp %s: %s",
                     backend_name, download_failure_label(failure));
        goto done;
    }
done:
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    if (succeeded) vr_error_clear(error);
    return succeeded;
}

bool vr_youtube_download_run(vr_db_pool *database, const vr_config *config,
                             const vr_download_job_lease *lease,
                             const char *url, const char *directory_key,
                             char **storage_key, uint64_t *size_bytes,
                             int64_t *duration_ms, vr_error *error) {
    return youtube_download_run_internal(database,config,lease,url,directory_key,
                         storage_key,size_bytes,duration_ms,NULL,error);
}

bool vr_youtube_download_run_worker(vr_db_pool *database, const vr_config *config,
                                    const vr_download_job_lease *lease,
                                    const char *url, const char *directory_key,
                                    char **storage_key, uint64_t *size_bytes,
                                    int64_t *duration_ms, bool *suspended,
                                    vr_error *error) {
    if (suspended==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing Worker pause output");
        return false;
    }
    return youtube_download_run_internal(database,config,lease,url,directory_key,
                         storage_key,size_bytes,duration_ms,suspended,error);
}

static bool run_ytdlp_resolver(const vr_config *config, const char *url,
                               const char *proxy, const char *cookie_path,
                               bool compatibility, char **output,
                               size_t *output_length, vr_error *error) {
    vr_source_args arguments = {0};
    int exit_code = -1;
    bool succeeded = false;
    const char *binary = config->download_binary == NULL
        ? "yt-dlp" : config->download_binary;
    if (!source_args_add_cstr(&arguments, binary, error) ||
        !source_args_add_cstr(&arguments, "--ignore-config", error) ||
        !source_args_add_cstr(&arguments, "--skip-download", error) ||
        !source_args_add_cstr(&arguments, "--flat-playlist", error) ||
        !source_args_add_cstr(&arguments, "--dump-single-json", error) ||
        !source_args_add_cstr(&arguments, "--playlist-end", error) ||
        !source_args_add_cstr(&arguments, "1", error) ||
        !source_args_add_cstr(&arguments, "--no-warnings", error)) goto done;
    if (proxy != NULL && proxy[0] != '\0' &&
        (!source_args_add_cstr(&arguments, "--proxy", error) ||
         !source_args_add_cstr(&arguments, proxy, error))) goto done;
    if (cookie_path != NULL && cookie_path[0] != '\0' &&
        (!source_args_add_cstr(&arguments, "--cookies", error) ||
         !source_args_add_cstr(&arguments, cookie_path, error))) goto done;
    if (!add_transport_args(&arguments, error) ||
        !build_extractor_args(compatibility, NULL, &arguments, error) ||
        !source_args_add_cstr(&arguments, "--", error) ||
        !source_args_add_cstr(&arguments, url, error)) goto done;
    if (!run_source_process(&arguments, VR_YOUTUBE_RESOLVER_OUTPUT_LIMIT,
                            VR_YOUTUBE_RESOLVER_TIMEOUT_SECONDS,
                            "YouTube source resolution timed out",
                            VR_ERROR_INVALID_ARGUMENT,
                            "failed to resolve YouTube channel/playlist",
                            output, output_length, &exit_code, error)) goto done;
    if (exit_code != 0 || *output_length > VR_YOUTUBE_RESOLVER_OUTPUT_LIMIT) {
        free(*output);
        *output = NULL;
        *output_length = 0U;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "failed to resolve YouTube channel/playlist");
        goto done;
    }
    succeeded = true;
done:
    source_args_clear(&arguments);
    return succeeded;
}

static bool metadata_string(const vr_json_document *document, const char *key,
                            const char **value, size_t *length) {
    return vr_json_object_string(document, key, value, length);
}

static bool extract_metadata_json(vr_db_pool *database,const vr_config *config,
        const char *url,char **json,size_t *json_length,metadata_process_control *control,vr_error *error) {
    char expected_id[12];
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    char *cookie_path = NULL;
    char *temporary_cookie_path = NULL;
    char *output = NULL;
    size_t output_length = 0U;
    bool cookies_enabled = false;
    bool compatibility = false;
    bool succeeded = false;
    int exit_code = -1;
    vr_json_document *metadata = NULL;
    const char *actual_id = NULL;
    size_t actual_id_length = 0U;

    if (json == NULL || json_length == NULL || database == NULL || config == NULL || url == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube metadata extraction arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_youtube_video_id_from_url(url, expected_id, error) ||
        !vr_settings_youtube_runtime_input_json(config, database,
                                                &cookies, &cookies_length,
                                                &proxy, &proxy_length,
                                                &cookies_enabled, &compatibility,
                                                error)) goto done;
    (void)proxy_length;
    if (!resolver_cookie_path(config, cookies_enabled, cookies, cookies_length,
                              &cookie_path, &temporary_cookie_path, error)) goto done;

    vr_source_args arguments = {0};
    const char *binary = config->download_binary == NULL
        ? "yt-dlp" : config->download_binary;
    bool args_ready = source_args_add_cstr(&arguments, binary, error) &&
        source_args_add_cstr(&arguments, "--ignore-config", error) &&
        source_args_add_cstr(&arguments, "--no-playlist", error) &&
        source_args_add_cstr(&arguments, "--skip-download", error) &&
        source_args_add_cstr(&arguments, "--dump-single-json", error) &&
        source_args_add_cstr(&arguments, "--no-warnings", error);
    if (args_ready && proxy != NULL && proxy[0] != '\0')
        args_ready = source_args_add_cstr(&arguments, "--proxy", error) &&
                     source_args_add_cstr(&arguments, proxy, error);
    if (args_ready && cookie_path != NULL && cookie_path[0] != '\0')
        args_ready = source_args_add_cstr(&arguments, "--cookies", error) &&
                     source_args_add_cstr(&arguments, cookie_path, error);
    if (args_ready)
        args_ready = add_transport_args(&arguments, error) &&
                     build_extractor_args(compatibility, NULL, &arguments, error) &&
                     source_args_add_cstr(&arguments, "--", error) &&
                     source_args_add_cstr(&arguments, url, error);
    if (!args_ready ||
        !run_source_process_controlled(&arguments, VR_YOUTUBE_METADATA_OUTPUT_LIMIT,
                            VR_YOUTUBE_METADATA_TIMEOUT_SECONDS,
                            "yt-dlp metadata extraction timed out",
                            VR_ERROR_INVALID_ARGUMENT,
                            "yt-dlp metadata is too large",
                            &output, &output_length, &exit_code, control,NULL,error)) {
        source_args_clear(&arguments);
        goto done;
    }
    source_args_clear(&arguments);
    if (exit_code != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "yt-dlp failed to extract metadata");
        goto done;
    }
    if (!vr_json_parse(output, output_length, VR_YOUTUBE_METADATA_OUTPUT_LIMIT,
                       &metadata, error)) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "yt-dlp returned invalid JSON metadata");
        goto done;
    }
    /* serde_json keeps the last duplicate object key. Validate the same
     * canonical view without changing the exact bytes returned to callers. */
    char *canonical=NULL;
    size_t canonical_length=0;
    vr_json_document *normalized=NULL;
    bool normalized_ok=vr_json_write_canonical(metadata,VR_YOUTUBE_METADATA_OUTPUT_LIMIT,
        &canonical,&canonical_length,error) &&
        vr_json_parse(canonical,canonical_length,VR_YOUTUBE_METADATA_OUTPUT_LIMIT,&normalized,error);
    free(canonical);
    if (!normalized_ok) { vr_json_document_free(normalized);goto done; }
    vr_json_document_free(metadata);metadata=normalized;
    if (!vr_json_object_string(metadata, "id", &actual_id, &actual_id_length) ||
        actual_id_length != 11U || memcmp(actual_id, expected_id, 11U) != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "yt-dlp video ID mismatch");
        goto done;
    }
    *json = output;
    *json_length = output_length;
    output = NULL;
    succeeded = true;
done:
    if (temporary_cookie_path != NULL) (void)unlink(temporary_cookie_path);
    free(temporary_cookie_path);
    free(cookie_path);
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    free(output);
    vr_json_document_free(metadata);
    return succeeded;
}

bool vr_youtube_extract_metadata_json(vr_db_pool *database,const vr_config *config,
        const char *url,char **json,size_t *json_length,vr_error *error) {
    return extract_metadata_json(database,config,url,json,json_length,NULL,error);
}
bool vr_youtube_extract_metadata_json_worker(vr_db_pool *database,const vr_config *config,
        const vr_download_job_lease *lease,bool *suspended,const char *url,
        char **json,size_t *json_length,vr_error *error) {
    if (!lease || !suspended) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"metadata worker lease required");return false;
    }
    metadata_process_control control={.database=database,.config=config,.lease=lease,.suspended=suspended};
    return extract_metadata_json(database,config,url,json,json_length,&control,error);
}
static bool resolve_alias(const vr_config *config, vr_db_pool *database,
                          const char *raw, vr_resolved_source *resolved,
                          vr_error *error) {
    char *normalized = NULL;
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    char *cookie_path = NULL;
    char *temporary_cookie_path = NULL;
    char *output = NULL;
    size_t output_length = 0U;
    bool cookies_enabled = false;
    bool compatibility = false;
    bool succeeded = false;
    vr_json_document *metadata = NULL;
    const char *type = NULL;
    size_t type_length = 0U;
    const char *playlist_id = NULL;
    size_t playlist_id_length = 0U;
    const char *identifier = NULL;
    size_t identifier_length = 0U;
    const char *channel_id = NULL;
    size_t channel_id_length = 0U;
    const char *title = NULL;
    size_t title_length = 0U;
    bool playlist_is_playlist;
    CURLU *parsed_url = NULL;
    if (!normalize_resolver_source_url(raw, &normalized, error) ||
        !vr_curl_runtime_init(error)) goto done;
    if (!source_url_parse(&parsed_url, normalized, false, error)) goto done;
    if (parsed_url == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_url must be a YouTube channel, playlist or @handle");
        goto done;
    }
    curl_url_cleanup(parsed_url);
    parsed_url = NULL;
    if (!vr_settings_youtube_runtime_input_json(config, database,
                                                &cookies, &cookies_length,
                                                &proxy, &proxy_length,
                                                &cookies_enabled, &compatibility,
                                                error)) goto done;
    (void)proxy_length;
    if (!resolver_cookie_path(config, cookies_enabled, cookies, cookies_length,
                              &cookie_path, &temporary_cookie_path, error)) goto done;
    if (!run_ytdlp_resolver(config, normalized, proxy, cookie_path,
                            compatibility, &output, &output_length, error)) goto done;
    if (!vr_json_parse(output, output_length, VR_YOUTUBE_RESOLVER_OUTPUT_LIMIT,
                       &metadata, error)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid yt-dlp source metadata");
        goto done;
    }
    (void)metadata_string(metadata, "playlist_id", &playlist_id, &playlist_id_length);
    (void)metadata_string(metadata, "_type", &type, &type_length);
    playlist_is_playlist = type != NULL && type_length == strlen("playlist") &&
                           memcmp(type, "playlist", type_length) == 0;
    if (playlist_id == NULL && playlist_is_playlist) {
        (void)metadata_string(metadata, "id", &playlist_id, &playlist_id_length);
    }
    (void)metadata_string(metadata, "channel_id", &channel_id, &channel_id_length);
    (void)metadata_string(metadata, "id", &identifier, &identifier_length);
    if (source_id_valid("playlist", playlist_id, playlist_id_length)) {
        memcpy(resolved->kind, "playlist", sizeof("playlist"));
        memcpy(resolved->id, playlist_id, playlist_id_length);
        resolved->id[playlist_id_length] = '\0';
    } else {
        if (channel_id == NULL) {
            channel_id = identifier;
            channel_id_length = identifier_length;
        }
        if (!source_id_valid("channel", channel_id, channel_id_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "cannot resolve YouTube channel/playlist ID");
            goto done;
        }
        memcpy(resolved->kind, "channel", sizeof("channel"));
        memcpy(resolved->id, channel_id, channel_id_length);
        resolved->id[channel_id_length] = '\0';
    }
    if (vr_json_object_has(metadata, "channel")) {
        (void)metadata_string(metadata, "channel", &title, &title_length);
    } else if (vr_json_object_has(metadata, "uploader")) {
        (void)metadata_string(metadata, "uploader", &title, &title_length);
    } else {
        (void)metadata_string(metadata, "title", &title, &title_length);
    }
    if (title != NULL && !trimmed_copy(title, title_length, 255U,
                                       &resolved->title, error)) goto done;
    succeeded = true;
done:
    if (temporary_cookie_path != NULL) (void)unlink(temporary_cookie_path);
    free(temporary_cookie_path);
    free(cookie_path);
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    free(normalized);
    free(output);
    curl_url_cleanup(parsed_url);
    vr_json_document_free(metadata);
    return succeeded;
}

static uint64_t scan_id_hash(const char *id) {
    uint64_t value = UINT64_C(1469598103934665603);
    size_t index;
    for (index = 0U; index < 11U; ++index) {
        value ^= (unsigned char)id[index];
        value *= UINT64_C(1099511628211);
    }
    return value;
}

static bool scan_feed_resize(vr_scan_feed *feed, size_t slot_count,
                             vr_error *error) {
    size_t *slots = calloc(slot_count, sizeof(*slots));
    size_t index;
    if (slots == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to index YouTube scan feed");
        return false;
    }
    for (index = 0U; index < feed->count; ++index) {
        size_t slot = (size_t)(scan_id_hash(feed->items[index].id) % slot_count);
        while (slots[slot] != 0U) slot = (slot + 1U) % slot_count;
        slots[slot] = index + 1U;
    }
    free(feed->slots);
    feed->slots = slots;
    feed->slot_count = slot_count;
    return true;
}

static bool scan_feed_add(vr_scan_feed *feed, const char *id,
                          bool has_date, int64_t published_at,
                          uint32_t published_nanoseconds,
                          vr_error *error) {
    size_t slot;
    size_t capacity;
    vr_scan_video *resized;
    if (feed->slot_count == 0U && !scan_feed_resize(feed, 1024U, error)) return false;
    if ((feed->count + 1U) * 10U >= feed->slot_count * 7U) {
        if (feed->slot_count > SIZE_MAX / 2U ||
            !scan_feed_resize(feed, feed->slot_count * 2U, error)) return false;
    }
    slot = (size_t)(scan_id_hash(id) % feed->slot_count);
    while (feed->slots[slot] != 0U) {
        const vr_scan_video *existing = &feed->items[feed->slots[slot] - 1U];
        if (memcmp(existing->id, id, 11U) == 0) return true;
        slot = (slot + 1U) % feed->slot_count;
    }
    if (feed->count >= 200000U) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "YouTube feed exceeded candidate budget");
        return false;
    }
    if (feed->count == feed->capacity) {
        capacity = feed->capacity == 0U ? 128U : feed->capacity * 2U;
        if (capacity > 200000U) capacity = 200000U;
        if (capacity > SIZE_MAX / sizeof(*resized)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube scan feed is too large");
            return false;
        }
        resized = realloc(feed->items, capacity * sizeof(*resized));
        if (resized == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube scan feed");
            return false;
        }
        feed->items = resized;
        feed->capacity = capacity;
    }
    memcpy(feed->items[feed->count].id, id, 11U);
    feed->items[feed->count].id[11] = '\0';
    feed->items[feed->count].has_published_at = has_date;
    feed->items[feed->count].published_at = published_at;
    feed->items[feed->count].published_nanoseconds = published_nanoseconds;
    feed->items[feed->count].sequence = feed->count;
    feed->items[feed->count].ingested = false;
    feed->slots[slot] = feed->count + 1U;
    ++feed->count;
    return true;
}

static bool scan_date_from_yyyymmdd(const char *text, size_t length,
                                    int64_t *epoch) {
    struct tm value;
    struct tm checked;
    char buffer[9];
    char *end;
    time_t parsed;
    int expected_year;
    int expected_month;
    int expected_day;
    if (length != 8U) return false;
    memcpy(buffer, text, 8U);
    buffer[8] = '\0';
    if (strspn(buffer, "0123456789") != 8U) return false;
    memset(&value, 0, sizeof(value));
    end = strptime(buffer, "%Y%m%d", &value);
    if (end == NULL || *end != '\0') return false;
    expected_year = value.tm_year;
    expected_month = value.tm_mon;
    expected_day = value.tm_mday;
    value.tm_isdst = 0;
    parsed = timegm(&value);
    if (parsed == (time_t)-1 || gmtime_r(&parsed, &checked) == NULL ||
        checked.tm_year != expected_year || checked.tm_mon != expected_month ||
        checked.tm_mday != expected_day) return false;
    *epoch = (int64_t)parsed;
    return true;
}

static bool scan_json_date(const vr_json_document *document,
                           bool *has_date, int64_t *published_at,
                           uint32_t *published_nanoseconds) {
    static const char *const timestamp_keys[] = {"timestamp", "release_timestamp"};
    static const char *const date_keys[] = {"upload_date", "release_date"};
    size_t index;
    int64_t value;
    const char *text;
    size_t length;
    *has_date = false;
    *published_nanoseconds = 0U;
    for (index = 0U; index < sizeof(timestamp_keys) / sizeof(timestamp_keys[0]); ++index) {
        if (vr_json_object_i64(document, timestamp_keys[index], &value)) {
            time_t converted = (time_t)value;
            struct tm checked;
            if ((int64_t)converted == value && gmtime_r(&converted, &checked) != NULL) {
                *has_date = true;
                *published_at = value;
                return true;
            }
        }
    }
    for (index = 0U; index < sizeof(date_keys) / sizeof(date_keys[0]); ++index) {
        if (vr_json_object_string(document, date_keys[index], &text, &length) &&
            scan_date_from_yyyymmdd(text, length, published_at)) {
            *has_date = true;
            return true;
        }
    }
    return true;
}

static bool scan_feed_parse_flat(char *output, size_t output_length,
                                 vr_scan_feed *feed, vr_error *error) {
    size_t cursor = 0U;
    while (cursor < output_length) {
        size_t width = 0U;
        if (!decode_utf8((const unsigned char *)output + cursor,
                         output_length - cursor, &width)) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE,
                         "yt-dlp returned non-UTF8 metadata");
            return false;
        }
        cursor += width;
    }
    cursor = 0U;
    if (output_length > VR_YOUTUBE_SCAN_OUTPUT_LIMIT) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube feed exceeded size budget");
        return false;
    }
    while (cursor < output_length) {
        size_t end = cursor;
        size_t length;
        char saved;
        vr_json_document *document = NULL;
        const char *id = NULL;
        size_t id_length = 0U;
        const char *live = NULL;
        size_t live_length = 0U;
        bool has_date;
        int64_t published_at = 0;
        uint32_t published_nanoseconds = 0U;
        vr_error ignored;
        while (end < output_length && output[end] != '\n') ++end;
        length = end - cursor;
        while (length > 0U && output[cursor + length - 1U] == '\r') --length;
        saved = output[cursor + length];
        output[cursor + length] = '\0';
        if (length != 0U && vr_json_parse(output + cursor, length,
                                           VR_YOUTUBE_SCAN_OUTPUT_LIMIT,
                                           &document, &ignored) &&
            vr_json_root_is_object(document) &&
            vr_json_object_string(document, "id", &id, &id_length) &&
            id_length == 11U &&
            (!vr_json_object_string(document, "live_status", &live, &live_length) ||
             !((live_length == strlen("is_live") && memcmp(live, "is_live", live_length) == 0) ||
               (live_length == strlen("is_upcoming") && memcmp(live, "is_upcoming", live_length) == 0)))) {
            size_t index;
            bool valid = true;
            for (index = 0U; index < id_length; ++index) {
                const unsigned char byte = (unsigned char)id[index];
                if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
                      (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
                      (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
                      byte == (unsigned char)'_' || byte == (unsigned char)'-')) valid = false;
            }
            if (valid && scan_json_date(document, &has_date, &published_at,
                                        &published_nanoseconds) &&
                !scan_feed_add(feed, id, has_date, published_at,
                               published_nanoseconds, error)) {
                vr_json_document_free(document);
                output[cursor + length] = saved;
                return false;
            }
        }
        vr_json_document_free(document);
        output[cursor + length] = saved;
        cursor = end < output_length ? end + 1U : end;
    }
    return true;
}

static int scan_video_compare(const void *left_pointer, const void *right_pointer) {
    const vr_scan_video *left = left_pointer;
    const vr_scan_video *right = right_pointer;
    if (left->has_published_at != right->has_published_at)
        return left->has_published_at ? -1 : 1;
    if (left->has_published_at && left->published_at != right->published_at)
        return left->published_at > right->published_at ? -1 : 1;
    if (left->has_published_at &&
        left->published_nanoseconds != right->published_nanoseconds)
        return left->published_nanoseconds > right->published_nanoseconds ? -1 : 1;
    return left->sequence < right->sequence ? -1 : left->sequence > right->sequence ? 1 : 0;
}

static void scan_feed_clear(vr_scan_feed *feed) {
    free(feed->items);
    free(feed->slots);
    memset(feed, 0, sizeof(*feed));
}

static vr_scan_video *scan_feed_find(vr_scan_feed *feed, const char *id) {
    size_t slot;
    if (feed->slot_count == 0U) return NULL;
    slot = (size_t)(scan_id_hash(id) % feed->slot_count);
    while (feed->slots[slot] != 0U) {
        vr_scan_video *item = &feed->items[feed->slots[slot] - 1U];
        if (memcmp(item->id, id, 11U) == 0) return item;
        slot = (slot + 1U) % feed->slot_count;
    }
    return NULL;
}

static bool scan_run_flat_feed(const vr_config *config, const char *url,
                               const char *proxy, const char *cookie_path,
                               bool compatibility, vr_scan_feed *feed,
                               vr_error *error) {
    vr_source_args arguments = {0};
    char *output = NULL;
    size_t output_length = 0U;
    int exit_code = -1;
    const char *binary = config->download_binary == NULL
        ? "yt-dlp" : config->download_binary;
    bool succeeded = false;
    if (!source_args_add_cstr(&arguments, binary, error) ||
        !source_args_add_cstr(&arguments, "--ignore-config", error) ||
        !source_args_add_cstr(&arguments, "--flat-playlist", error) ||
        !source_args_add_cstr(&arguments, "--dump-json", error) ||
        !source_args_add_cstr(&arguments, "--no-warnings", error) ||
        !source_args_add_cstr(&arguments, "--no-playlist-reverse", error)) goto done;
    if (proxy != NULL && proxy[0] != '\0' &&
        (!source_args_add_cstr(&arguments, "--proxy", error) ||
         !source_args_add_cstr(&arguments, proxy, error))) goto done;
    if (cookie_path != NULL && cookie_path[0] != '\0' &&
        (!source_args_add_cstr(&arguments, "--cookies", error) ||
         !source_args_add_cstr(&arguments, cookie_path, error))) goto done;
    if (!add_transport_args(&arguments, error) ||
        !build_extractor_args(compatibility, NULL, &arguments, error) ||
        !source_args_add_cstr(&arguments, "--", error) ||
        !source_args_add_cstr(&arguments, url, error) ||
        !run_source_process(&arguments, VR_YOUTUBE_SCAN_OUTPUT_LIMIT,
                            VR_YOUTUBE_SCAN_TIMEOUT_SECONDS,
                            "yt-dlp source scan exceeded 4 minutes",
                            VR_ERROR_UNAVAILABLE,
                            "YouTube feed exceeded size budget",
                            &output, &output_length, &exit_code, error)) goto done;
    if (exit_code != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "yt-dlp source scan returned exit status %d", exit_code);
        goto done;
    }
    succeeded = scan_feed_parse_flat(output, output_length, feed, error);
done:
    free(output);
    source_args_clear(&arguments);
    return succeeded;
}

static bool scan_parse_rfc3339(const char *text, size_t length, int64_t *epoch,
                               uint32_t *nanoseconds) {
    struct tm value;
    struct tm checked;
    size_t cursor = 19U;
    static const size_t offsets[6] = {0U, 5U, 8U, 11U, 14U, 17U};
    static const size_t widths[6] = {4U, 2U, 2U, 2U, 2U, 2U};
    int fields[6] = {0};
    size_t field;
    int offset_sign = 0, offset_hour = 0, offset_minute = 0;
    uint32_t fraction = 0U;
    size_t fraction_digits = 0U;
    time_t parsed;
    if (length < 20U || length >= 128U) return false;
    if (text[4] != '-' || text[7] != '-' ||
        (text[10] != 'T' && text[10] != 't') ||
        text[13] != ':' || text[16] != ':') return false;
    for (field = 0U; field < 6U; ++field) {
        size_t index;
        for (index = 0U; index < widths[field]; ++index) {
            const char byte = text[offsets[field] + index];
            if (byte < '0' || byte > '9') return false;
            fields[field] = fields[field] * 10 + (byte - '0');
        }
    }
    if (cursor < length && text[cursor] == '.') {
        ++cursor;
        while (cursor < length && text[cursor] >= '0' && text[cursor] <= '9') {
            if (fraction_digits < 9U)
                fraction = fraction * 10U + (uint32_t)(text[cursor] - '0');
            ++fraction_digits;
            ++cursor;
        }
        if (fraction_digits == 0U) return false;
        while (fraction_digits < 9U) {
            fraction *= 10U;
            ++fraction_digits;
        }
    }
    if (cursor < length && (text[cursor] == 'Z' || text[cursor] == 'z')) {
        ++cursor;
    } else if (cursor + 6U == length &&
               (text[cursor] == '+' || text[cursor] == '-')) {
        size_t index;
        offset_sign = text[cursor] == '+' ? 1 : -1;
        if (text[cursor + 3U] != ':') return false;
        for (index = 1U; index <= 5U; ++index) {
            if (index == 3U) continue;
            if (text[cursor + index] < '0' || text[cursor + index] > '9') return false;
        }
        offset_hour = (text[cursor + 1U] - '0') * 10 + (text[cursor + 2U] - '0');
        offset_minute = (text[cursor + 4U] - '0') * 10 + (text[cursor + 5U] - '0');
        cursor += 6U;
        if (offset_hour > 23 || offset_minute > 59) return false;
    } else {
        return false;
    }
    if (cursor != length || fields[1] < 1 || fields[1] > 12 ||
        fields[2] < 1 || fields[2] > 31 || fields[3] > 23 ||
        fields[4] > 59 || fields[5] > 60) return false;
    memset(&value, 0, sizeof(value));
    value.tm_year = fields[0] - 1900;
    value.tm_mon = fields[1] - 1;
    value.tm_mday = fields[2];
    value.tm_hour = fields[3];
    value.tm_min = fields[4];
    value.tm_sec = fields[5] == 60 ? 59 : fields[5];
    value.tm_isdst = 0;
    parsed = timegm(&value);
    if (gmtime_r(&parsed, &checked) == NULL ||
        checked.tm_year != fields[0] - 1900 || checked.tm_mon != fields[1] - 1 ||
        checked.tm_mday != fields[2] || checked.tm_hour != fields[3] ||
        checked.tm_min != fields[4] || checked.tm_sec != value.tm_sec) return false;
    *epoch = (int64_t)parsed + (fields[5] == 60 ? 1 : 0) - (int64_t)offset_sign *
             ((int64_t)offset_hour * 3600 + (int64_t)offset_minute * 60);
    *nanoseconds = fraction;
    return true;
}

static bool scan_xml_tag(const char *start, const char *end, const char *tag,
                         const char **value, size_t *value_length) {
    char opening[64];
    char closing[64];
    size_t tag_length = strlen(tag);
    const char *found;
    const char *finish;
    if (tag_length + 3U >= sizeof(opening)) return false;
    (void)snprintf(opening, sizeof(opening), "<%s>", tag);
    (void)snprintf(closing, sizeof(closing), "</%s>", tag);
    found = strstr(start, opening);
    if (found == NULL || found >= end) return false;
    found += strlen(opening);
    finish = strstr(found, closing);
    if (finish == NULL || finish > end) return false;
    *value = found;
    *value_length = (size_t)(finish - found);
    return true;
}

static size_t scan_rss_write(char *data, size_t size, size_t count, void *context) {
    vr_source_buffer *buffer = context;
    size_t length;
    vr_error ignored;
    if (size != 0U && count > SIZE_MAX / size) return 0U;
    length = size * count;
    return source_buffer_append(buffer, data, length, &ignored) ? length : 0U;
}

static bool scan_fetch_rss(const char *kind, const char *id, const char *proxy,
                           vr_scan_feed *feed, vr_error *error) {
    static const char default_user_agent[] =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
    CURL *client = NULL;
    vr_source_buffer response = {0};
    char url[256];
    char *escaped = NULL;
    long status = 0L;
    CURLcode code;
    const char *parameter = strcmp(kind, "channel") == 0 ? "channel_id" : "playlist_id";
    const char *user_agent = getenv("YOUTUBE_USER_AGENT");
    const char *cursor;
    bool succeeded = false;
    int url_length;
    if (!vr_curl_runtime_init(error)) return false;
    if (user_agent == NULL) user_agent = default_user_agent;
    escaped = curl_easy_escape(NULL, id, 0);
    if (escaped == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to encode YouTube RSS source ID");
        goto done;
    }
    url_length = snprintf(url, sizeof(url),
                          "https://www.youtube.com/feeds/videos.xml?%s=%s",
                          parameter, escaped);
    curl_free(escaped);
    escaped = NULL;
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube RSS URL is too long");
        goto done;
    }
    client = curl_easy_init();
    if (client == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize YouTube RSS request");
        goto done;
    }
    (void)curl_easy_setopt(client, CURLOPT_URL, url);
    (void)curl_easy_setopt(client, CURLOPT_TIMEOUT, 20L);
    (void)curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L);
    (void)curl_easy_setopt(client, CURLOPT_FOLLOWLOCATION, 0L);
    (void)curl_easy_setopt(client, CURLOPT_USERAGENT, user_agent);
    (void)curl_easy_setopt(client, CURLOPT_WRITEFUNCTION, scan_rss_write);
    (void)curl_easy_setopt(client, CURLOPT_WRITEDATA, &response);
    if (proxy != NULL && proxy[0] != '\0') (void)curl_easy_setopt(client, CURLOPT_PROXY, proxy);
    code = curl_easy_perform(client);
    if (code != CURLE_OK) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube RSS request failed");
        goto done;
    }
    (void)curl_easy_getinfo(client, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200L || status >= 300L) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube RSS request failed with HTTP %ld", status);
        goto done;
    }
    if (response.data == NULL || strstr(response.data, "<feed") == NULL ||
        strstr(response.data, "</feed>") == NULL) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube RSS response is not an Atom feed");
        goto done;
    }
    cursor = response.data;
    while ((cursor = strstr(cursor, "<entry")) != NULL) {
        const char *entry_end = strstr(cursor, "</entry>");
        const char *video_id = NULL;
        const char *published = NULL;
        size_t video_id_length = 0U;
        size_t published_length = 0U;
        int64_t date;
        uint32_t nanoseconds = 0U;
        size_t index;
        bool valid = true;
        if (entry_end == NULL) break;
        if (scan_xml_tag(cursor, entry_end, "yt:videoId", &video_id, &video_id_length) &&
            video_id_length == 11U) {
            for (index = 0U; index < video_id_length; ++index) {
                const unsigned char byte = (unsigned char)video_id[index];
                if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
                      (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
                      (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
                      byte == (unsigned char)'_' || byte == (unsigned char)'-')) valid = false;
            }
            if (valid && scan_xml_tag(cursor, entry_end, "published",
                                      &published, &published_length)) {
                while (published_length > 0U && isspace((unsigned char)*published)) {
                    ++published;
                    --published_length;
                }
                while (published_length > 0U &&
                       isspace((unsigned char)published[published_length - 1U]))
                    --published_length;
                if (!scan_parse_rfc3339(published, published_length, &date,
                                        &nanoseconds)) {
                    vr_error_set(error, VR_ERROR_UNAVAILABLE,
                                 "invalid YouTube RSS published date");
                    goto done;
                }
                if (!scan_feed_add(feed, video_id, true, date, nanoseconds, error))
                    goto done;
            }
        }
        cursor = entry_end + strlen("</entry>");
    }
    succeeded = true;
done:
    free(escaped);
    if (client != NULL) curl_easy_cleanup(client);
    source_buffer_clear(&response);
    return succeeded;
}

static bool query(vr_db_pool *database, const char *sql, int parameter_count,
                  const char *const parameters[], vr_db_result **result,
                  vr_error *error) {
    return vr_db_query_params(database, sql, parameter_count, parameters,
                              result, error);
}

static bool copy_json_column(vr_db_result *result, char **json,
                             size_t *json_length, vr_error *error) {
    const char *value;
    size_t length = 0U;
    char *copy;
    if (vr_db_result_rows(result) != 1U || vr_db_result_columns(result) < 1U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned invalid YouTube source JSON");
        return false;
    }
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || length > VR_YOUTUBE_SOURCES_JSON_LIMIT || length == SIZE_MAX) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned invalid YouTube source JSON");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source JSON");
        return false;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool copy_result_text(vr_db_result *result, size_t row, size_t column,
                             char **text, vr_error *error) {
    size_t length = 0U;
    const char *value;
    *text = NULL;
    if (vr_db_result_is_null(result, row, column)) return true;
    value = vr_db_result_value(result, row, column, &length);
    if (value == NULL || length == SIZE_MAX) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid YouTube source value");
        return false;
    }
    *text = malloc(length + 1U);
    if (*text == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source value");
        return false;
    }
    memcpy(*text, value, length);
    (*text)[length] = '\0';
    return true;
}

static bool source_uuid_from_path(const char *path, char output[37],
                                  vr_error *error) {
    static const char source_path[] = "/youtube/sources/";
    const char *start;
    const char *end;
    size_t length;
    size_t index;
    if (path == NULL) goto invalid;
    start = strstr(path, source_path);
    if (start == NULL) goto invalid;
    start += sizeof(source_path) - 1U;
    end = start;
    /* The HTTP layer passes only the decoded URI path, never the query.
     * An encoded question mark belongs to the UUID segment and must fail
     * validation rather than selecting a different source row. */
    while (*end != '\0' && *end != '/') ++end;
    length = (size_t)(end - start);
    if (length != 36U) goto invalid;
    for (index = 0U; index < length; ++index) {
        const char byte = start[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') goto invalid;
        } else if (!((byte >= '0' && byte <= '9') ||
                     (byte >= 'a' && byte <= 'f') ||
                     (byte >= 'A' && byte <= 'F'))) {
            goto invalid;
        }
    }
    memcpy(output, start, length);
    output[length] = '\0';
    return true;
invalid:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube source ID");
    return false;
}

/* Original Axum typed Json/Optional<Json> extraction before any service work.
 * Exact existing canonical method/path only, no raw alias qualification. */
typedef enum { YT_POST_TEXT,YT_POST_BOOL,YT_POST_I32,YT_POST_DATE } yt_post_type;
typedef struct {const char *key;yt_post_type type;bool required,nullable;} yt_post_field;
unsigned int vr_youtube_post_preflight(const char *handler,const char *path,
    const char *body,size_t length,bool json_mime,bool mime_present) {
    static const yt_post_field create[]={
        {"source_type",YT_POST_TEXT,false,true},{"source_id",YT_POST_TEXT,false,true},
        {"source_url",YT_POST_TEXT,false,true},{"license",YT_POST_TEXT,false,false},
        {"proof_url",YT_POST_TEXT,false,true},{"enabled",YT_POST_BOOL,false,false},
        {"scan_interval_minutes",YT_POST_I32,false,false},{"scan_limit",YT_POST_I32,false,false},
        {"auto_process",YT_POST_BOOL,false,false}};
    static const yt_post_field scan[]={{"limit",YT_POST_I32,false,true},{"auto_process",YT_POST_BOOL,false,true}};
    static const yt_post_field identity[]={
        {"source_type",YT_POST_TEXT,true,false},{"source_id",YT_POST_TEXT,true,false},
        {"since",YT_POST_DATE,false,true},{"limit",YT_POST_I32,false,false},{"auto_process",YT_POST_BOOL,false,false}};
    static const yt_post_field ingest[]={
        {"url",YT_POST_TEXT,true,false},{"license",YT_POST_TEXT,false,false},
        {"proof_url",YT_POST_TEXT,false,true},{"auto_publish",YT_POST_BOOL,false,true}};
    const yt_post_field *fields=NULL;size_t count=0U;bool optional=false;
    if (!handler || !path) return 404U;
    const char *local=!strncmp(path,"/api/v1",7U)?path+7U:path;
    if (!strcmp(handler,"create_source") && !strcmp(local,"/youtube/sources")) {
        fields=create;count=sizeof(create)/sizeof(create[0]);
    } else if (!strcmp(handler,"scan_source") && !strcmp(local,"/youtube/scan")) {
        fields=identity;count=sizeof(identity)/sizeof(identity[0]);
    } else if (!strcmp(handler,"ingest_single") && !strcmp(local,"/youtube/ingest")) {
        fields=ingest;count=sizeof(ingest)/sizeof(ingest[0]);
    } else if (!strcmp(handler,"scan_source_by_row_id") || !strcmp(handler,"start_source_scan")) {
        static const char prefix[]="/youtube/sources/";char id[37];vr_error err;
        const char *suffix=!strcmp(handler,"start_source_scan")?"/scan/start":"/scan";
        if (strncmp(local,prefix,sizeof(prefix)-1U)) return 404U;
        if (!source_uuid_from_path(local,id,&err)) return 400U;
        if (strcmp(local+sizeof(prefix)-1U+36U,suffix)) return 404U;
        fields=scan;count=sizeof(scan)/sizeof(scan[0]);optional=true;
    } else return 404U;
    /* No new acceptance of nonempty bodies without JSON MIME. */
    if (!mime_present && !length && optional) return 0U;
    if (!json_mime) return 415U;
    if (length>VR_YOUTUBE_SOURCES_JSON_LIMIT) return 413U;
    vr_json_document *doc=NULL;vr_error err;
    if (!vr_json_parse(body,length,VR_YOUTUBE_SOURCES_JSON_LIMIT,&doc,&err))
        return err.code==VR_ERROR_OUT_OF_MEMORY?500U:400U;
    unsigned int status=422U;
    if (!vr_json_root_is_object(doc)) goto done;
    vr_json_value root=vr_json_root_value(doc);
    for (size_t i=0U;i<count;++i) {
        const yt_post_field *f=&fields[i];size_t n=vr_json_object_key_count(doc,f->key);
        if (n>1U || (!n && f->required)) goto done;
        if (!n) continue;
        vr_json_value v=vr_json_object_get_value(doc,root,f->key);
        if (vr_json_value_is_null(doc,v)) {if (!f->nullable) goto done;continue;}
        if (f->type==YT_POST_BOOL) {
            bool b;if (!vr_json_value_is_bool(doc,v,&b)) goto done;
        } else if (f->type==YT_POST_I32) {
            int64_t k;if(!vr_json_value_i64(doc,v,&k)||k<INT32_MIN||k>INT32_MAX) goto done;
        } else {
            const char *s=NULL;size_t nbytes=0U;
            if (!vr_json_value_is_string(doc,v,&s,&nbytes)) goto done;
            if (memchr(s,'\0',nbytes)) {status=400U;goto done;}
            if (f->type==YT_POST_DATE) {
                int64_t epoch;uint32_t ns;
                if (!scan_parse_rfc3339(s,nbytes,&epoch,&ns)) goto done;
            }
        }
    }
    status=0U;
done:
    vr_json_document_free(doc);return status;
}

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width) {
    size_t needed;
    uint32_t codepoint;
    size_t index;
    if (remaining == 0U) return false;
    if (text[0] < 0x80U) {
        *width = 1U;
        return true;
    }
    if (text[0] >= 0xc2U && text[0] <= 0xdfU) {
        needed = 2U;
        codepoint = (uint32_t)(text[0] & 0x1fU);
    } else if (text[0] >= 0xe0U && text[0] <= 0xefU) {
        needed = 3U;
        codepoint = (uint32_t)(text[0] & 0x0fU);
    } else if (text[0] >= 0xf0U && text[0] <= 0xf4U) {
        needed = 4U;
        codepoint = (uint32_t)(text[0] & 0x07U);
    } else {
        return false;
    }
    if (remaining < needed) return false;
    for (index = 1U; index < needed; ++index) {
        if ((text[index] & 0xc0U) != 0x80U) return false;
        codepoint = (codepoint << 6U) | (uint32_t)(text[index] & 0x3fU);
    }
    if ((needed == 3U && codepoint < 0x800U) ||
        (needed == 4U && codepoint < 0x10000U) ||
        (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU) {
        return false;
    }
    *width = needed;
    return true;
}

static bool unicode_whitespace(uint32_t codepoint) {
    return (codepoint >= 0x09U && codepoint <= 0x0dU) || codepoint == 0x20U ||
           codepoint == 0x85U || codepoint == 0xa0U || codepoint == 0x1680U ||
           (codepoint >= 0x2000U && codepoint <= 0x200aU) ||
           codepoint == 0x2028U || codepoint == 0x2029U || codepoint == 0x202fU ||
           codepoint == 0x205fU || codepoint == 0x3000U;
}

static bool trim_utf8_span(const char *text, size_t length,
                           size_t *start, size_t *end) {
    size_t cursor = 0U;
    size_t first = length;
    size_t last = 0U;
    while (cursor < length) {
        size_t width = 0U;
        uint32_t codepoint;
        if ((unsigned char)text[cursor] == 0U ||
            !decode_utf8((const unsigned char *)text + cursor, length - cursor, &width)) {
            return false;
        }
        /* Decode the scalar value after its byte width has been checked. */
        if (width == 1U) {
            codepoint = (uint32_t)(unsigned char)text[cursor];
        } else {
            size_t index;
            const unsigned char *bytes = (const unsigned char *)text + cursor;
            if (width == 2U) codepoint = (uint32_t)(bytes[0] & 0x1fU);
            else if (width == 3U) codepoint = (uint32_t)(bytes[0] & 0x0fU);
            else codepoint = (uint32_t)(bytes[0] & 0x07U);
            for (index = 1U; index < width; ++index)
                codepoint = (codepoint << 6U) | (uint32_t)(bytes[index] & 0x3fU);
        }
        if (!unicode_whitespace(codepoint)) {
            if (first == length) first = cursor;
            last = cursor + width;
        }
        cursor += width;
    }
    *start = first == length ? 0U : first;
    *end = first == length ? 0U : last;
    return true;
}

static bool trimmed_copy(const char *text, size_t length, size_t max_characters,
                         char **copy, vr_error *error) {
    size_t start;
    size_t end;
    size_t cursor;
    size_t characters = 0U;
    size_t copied_end;
    char *result;
    *copy = NULL;
    if (!trim_utf8_span(text, length, &start, &end)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid UTF-8 YouTube source text");
        return false;
    }
    if (start == end) return true;
    cursor = start;
    copied_end = start;
    while (cursor < end && characters < max_characters) {
        size_t width = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, end - cursor, &width)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid UTF-8 YouTube source text");
            return false;
        }
        cursor += width;
        copied_end = cursor;
        ++characters;
    }
    result = malloc(copied_end - start + 1U);
    if (result == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source text");
        return false;
    }
    memcpy(result, text + start, copied_end - start);
    result[copied_end - start] = '\0';
    *copy = result;
    return true;
}

static bool optional_text_value(const vr_json_document *document, vr_json_value value,
                                const char *key, bool trim_and_limit,
                                size_t max_characters, vr_patch_text *field,
                                vr_error *error) {
    const char *text;
    size_t length;
    memset(field, 0, sizeof(*field));
    field->present = value != NULL;
    if (!value || vr_json_value_is_null(document,value)) return true;
    if (!vr_json_value_is_string(document, value, &text, &length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be a string or null", key);
        return false;
    }
    if (trim_and_limit) {
        if (!trimmed_copy(text, length, max_characters, &field->owned, error)) return false;
        field->value = field->owned;
    } else {
        if (memchr(text, '\0', length) != NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s contains a NUL character", key);
            return false;
        }
        field->owned = malloc(length + 1U);
        if (field->owned == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source field");
            return false;
        }
        memcpy(field->owned, text, length);
        field->owned[length] = '\0';
        field->value = field->owned;
    }
    return true;
}

static bool optional_text(const vr_json_document *document, const char *key,
                          bool trim_and_limit, size_t max_characters,
                          vr_patch_text *field, vr_error *error) {
    return optional_text_value(document,
        vr_json_object_get_value(document,vr_json_root_value(document),key),
        key,trim_and_limit,max_characters,field,error);
}

static bool optional_boolean(const vr_json_document *document, vr_json_value value,
                             const char *key, char storage[6],
                             const char **parameter, vr_error *error) {
    bool parsed;
    *parameter = NULL;
    if (!value || vr_json_value_is_null(document,value)) return true;
    if (!vr_json_value_is_bool(document, value, &parsed)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be a boolean or null", key);
        return false;
    }
    (void)snprintf(storage, 6U, "%s", parsed ? "true" : "false");
    *parameter = storage;
    return true;
}

static bool optional_integer(const vr_json_document *document, vr_json_value value,
                             const char *key, int64_t minimum, int64_t maximum,
                             char storage[32], const char **parameter,
                             vr_error *error) {
    int64_t parsed;
    *parameter = NULL;
    if (!value || vr_json_value_is_null(document,value)) return true;
    if (!vr_json_value_i64(document, value, &parsed) ||
        parsed < minimum || parsed > maximum) {
        if (strcmp(key, "scan_interval_minutes") == 0) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "scan_interval_minutes must be 1..1440");
        } else {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "scan_limit must be 1..200");
        }
        return false;
    }
    (void)snprintf(storage, 32U, "%lld", (long long)parsed);
    *parameter = storage;
    return true;
}

static bool valid_license(const char *license) {
    return license != NULL &&
           (strcmp(license, "own") == 0 || strcmp(license, "authorized") == 0 ||
            strcmp(license, "cc") == 0 || strcmp(license, "unknown") == 0);
}

static bool load_source_json(vr_db_pool *database, const char *id,
                             char **json, size_t *json_length,
                             vr_error *error) {
#define VR_YT_SOURCE_US(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define VR_YT_SOURCE_UTC(expr) "CASE WHEN " expr " IS NULL THEN NULL ELSE " \
    " to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " VR_YT_SOURCE_US(expr) "='000000' THEN ''" \
    " WHEN right(" VR_YT_SOURCE_US(expr) ",3)='000' THEN '.'||left(" \
    VR_YT_SOURCE_US(expr) ",3) ELSE '.'||" VR_YT_SOURCE_US(expr) " END||'Z' END"
    static const char front[]=
        "SELECT CASE WHEN source_row.created_at IS NULL OR source_row.updated_at IS NULL"
        " OR source_row.scan_running IS NULL OR NOT isfinite(source_row.created_at) OR NOT isfinite(source_row.updated_at)"
        " OR COALESCE(NOT isfinite(source_row.last_scan_started_at),false)"
        " OR COALESCE(NOT isfinite(source_row.last_scan_finished_at),false)"
        " OR COALESCE(NOT isfinite(source_row.last_nonempty_scan_finished_at),false)"
        " THEN NULL ELSE (to_jsonb(source_row)||jsonb_build_object("
        "'created_at'," VR_YT_SOURCE_UTC("source_row.created_at") ","
        "'updated_at'," VR_YT_SOURCE_UTC("source_row.updated_at") ","
        "'last_scan_started_at'," VR_YT_SOURCE_UTC("source_row.last_scan_started_at") ","
        "'last_scan_finished_at'," VR_YT_SOURCE_UTC("source_row.last_scan_finished_at") ","
        "'last_nonempty_scan_finished_at'," VR_YT_SOURCE_UTC("source_row.last_nonempty_scan_finished_at")
        "))::text END FROM (";
#undef VR_YT_SOURCE_UTC
#undef VR_YT_SOURCE_US
    static const char tail[]=" WHERE id=$1::uuid) source_row";
    char sql[sizeof(front)+sizeof(source_fields_sql)+sizeof(tail)];
    const char *parameters[] = {id};
    vr_db_result *result = NULL;
    bool succeeded = false;
    int sql_length = snprintf(sql,sizeof(sql),"%s%s%s",front,source_fields_sql,tail);
    if (sql_length < 0 || (size_t)sql_length >= sizeof(sql)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to build YouTube source query");
        return false;
    }
    if (!query(database, sql, 1, parameters, &result, error)) return false;
    if (vr_db_result_rows(result) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "source not found");
    } else if (vr_db_result_is_null(result,0U,0U)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"source receipt cannot decode as Chrono UTC");
    } else {
        succeeded = copy_json_column(result, json, json_length, error);
    }
    vr_db_result_free(result);
    return succeeded;
}

static bool create_boolean(const vr_json_document *document, const char *key,
                           bool fallback, bool *value, vr_error *error) {
    vr_json_value item;
    if (!vr_json_object_has(document, key)) {
        *value = fallback;
        return true;
    }
    item = vr_json_object_get_value(document, vr_json_root_value(document), key);
    if (item == NULL || !vr_json_value_is_bool(document, item, value)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be a boolean", key);
        return false;
    }
    return true;
}

static bool create_integer(const vr_json_document *document, const char *key,
                           int64_t fallback, int64_t minimum, int64_t maximum,
                           int64_t *value, vr_error *error) {
    vr_json_value item;
    if (!vr_json_object_has(document, key)) {
        *value = fallback;
        return true;
    }
    item = vr_json_object_get_value(document, vr_json_root_value(document), key);
    if (item == NULL || !vr_json_value_i64(document, item, value)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be an integer", key);
        return false;
    }
    if (*value < minimum || *value > maximum) {
        if (strcmp(key, "scan_interval_minutes") == 0)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "scan_interval_minutes must be 1..1440");
        else
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "scan_limit must be 1..200");
        return false;
    }
    return true;
}

static bool requested_source_type(const char *text, char **type,
                                  vr_error *error) {
    *type = NULL;
    if (text == NULL) return true;
    if (strcmp(text, "channel") != 0 && strcmp(text, "playlist") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_type must be channel or playlist");
        return false;
    }
    *type = strdup(text);
    if (*type == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source type");
        return false;
    }
    return true;
}

static bool resolve_source_input(const vr_config *config, vr_db_pool *database,
                                 const char *type, const char *source_id,
                                 const char *source_url,
                                 vr_resolved_source *resolved,
                                 vr_error *error) {
    bool found = false;
    size_t source_id_length;
    memset(resolved, 0, sizeof(*resolved));
    if (type != NULL && strcmp(type, "channel") != 0 && strcmp(type, "playlist") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_type must be channel or playlist");
        return false;
    }
    if (source_url != NULL) {
        if (!direct_source(source_url, resolved, &found, error)) return false;
        if (!found && !resolve_alias(config, database, source_url, resolved, error)) return false;
    } else {
        if (type == NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "source_type/source_id or source_url is required");
            return false;
        }
        if (source_id == NULL) source_id = "";
        source_id_length = strlen(source_id);
        if (!source_id_valid(type, source_id, source_id_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source ID is malformed");
            return false;
        }
        (void)snprintf(resolved->kind, sizeof(resolved->kind), "%s", type);
        memcpy(resolved->id, source_id, source_id_length + 1U);
    }
    if (type != NULL && strcmp(type, resolved->kind) != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_url resolved as %s, but source_type is %s",
                     resolved->kind, type);
        free(resolved->title);
        resolved->title = NULL;
        return false;
    }
    return true;
}

static bool make_uuid(char output[37], vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t input_index;
    size_t output_index = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create a YouTube source ID");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (input_index = 0U; input_index < sizeof(bytes); ++input_index) {
        if (input_index == 4U || input_index == 6U ||
            input_index == 8U || input_index == 10U) output[output_index++] = '-';
        output[output_index++] = hex[bytes[input_index] >> 4U];
        output[output_index++] = hex[bytes[input_index] & 0x0fU];
    }
    output[output_index] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

bool vr_youtube_sources_create_json(vr_db_pool *database, const vr_config *config,
                                    const char *body, size_t body_length,
                                    char **json, size_t *json_length,
                                    vr_error *error) {
    static const char insert_sql[] =
        "INSERT INTO youtube_sources(id,source_type,source_id,source_url,display_name,"
        "license,proof_url,enabled,scan_interval_minutes,scan_limit,auto_process,"
        "last_scan_discovered_count,last_scan_created_count,"
        "last_scan_started_pipeline_count,last_scan_skipped_duplicates) "
        "VALUES($1::uuid,$2::youtube_source_type,$3,$4,$5,$6::youtube_source_license,"
        "$7,$8::boolean,$9::integer,$10::integer,$11::boolean,0,0,0,0) "
        "ON CONFLICT(source_type,source_id) DO UPDATE SET "
        "source_url=EXCLUDED.source_url,"
        "display_name=COALESCE(EXCLUDED.display_name,youtube_sources.display_name),"
        "license=EXCLUDED.license,proof_url=EXCLUDED.proof_url,"
        "enabled=EXCLUDED.enabled,scan_interval_minutes=EXCLUDED.scan_interval_minutes,"
        "scan_limit=EXCLUDED.scan_limit,auto_process=EXCLUDED.auto_process,updated_at=now() "
        "RETURNING id::text";
    vr_json_document *document = NULL;
    vr_db_result *result = NULL;
    vr_patch_text type_field = {0};
    vr_patch_text identifier_field = {0};
    vr_patch_text url_field = {0};
    vr_patch_text license_field = {0};
    vr_patch_text proof_field = {0};
    vr_resolved_source resolved = {{0}, {0}, NULL};
    char *requested_type = NULL;
    char source_uuid[37];
    char canonical_url[256];
    char enabled_text[6];
    char auto_text[6];
    char interval_text[32];
    char limit_text[32];
    char *row_id = NULL;
    size_t row_id_length = 0U;
    int64_t interval = 60;
    int64_t limit = 20;
    bool enabled = true;
    bool auto_process = true;
    const char *parameters[11];
    int canonical_length;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    if (!vr_json_parse(body, body_length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                       &document, error)) return false;
    if (!vr_json_root_is_object(document)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "request body must be a JSON object");
        goto done;
    }
    if (!optional_text(document, "source_type", true, SIZE_MAX, &type_field, error) ||
        !optional_text(document, "source_id", true, SIZE_MAX, &identifier_field, error) ||
        !optional_text(document, "source_url", true, SIZE_MAX, &url_field, error) ||
        !optional_text(document, "proof_url", true, SIZE_MAX, &proof_field, error)) goto done;
    if (!vr_json_object_has(document, "license")) {
        license_field.value = "own";
    } else if (vr_json_object_is_null(document, "license") ||
               !optional_text(document, "license", false, 0U, &license_field, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "license must be a string");
        goto done;
    }
    if (!create_boolean(document, "enabled", true, &enabled, error) ||
        !create_boolean(document, "auto_process", true, &auto_process, error) ||
        !create_integer(document, "scan_interval_minutes", 60, 1, 1440,
                        &interval, error) ||
        !create_integer(document, "scan_limit", 20, 1, 200, &limit, error)) goto done;
    if (!valid_license(license_field.value)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported source license");
        goto done;
    }
    if (!requested_source_type(type_field.value, &requested_type, error) ||
        !resolve_source_input(config, database, requested_type,
                              identifier_field.value, url_field.value,
                              &resolved, error)) goto done;
    if (!make_uuid(source_uuid, error)) goto done;
    if (strcmp(resolved.kind, "channel") == 0) {
        canonical_length = snprintf(canonical_url, sizeof(canonical_url),
                                    "https://www.youtube.com/channel/%s", resolved.id);
    } else {
        canonical_length = snprintf(canonical_url, sizeof(canonical_url),
                                    "https://www.youtube.com/playlist?list=%s", resolved.id);
    }
    if (canonical_length < 0 || (size_t)canonical_length >= sizeof(canonical_url)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to build canonical YouTube source URL");
        goto done;
    }
    (void)snprintf(enabled_text, sizeof(enabled_text), "%s", enabled ? "true" : "false");
    (void)snprintf(auto_text, sizeof(auto_text), "%s", auto_process ? "true" : "false");
    (void)snprintf(interval_text, sizeof(interval_text), "%lld", (long long)interval);
    (void)snprintf(limit_text, sizeof(limit_text), "%lld", (long long)limit);
    parameters[0] = source_uuid;
    parameters[1] = resolved.kind;
    parameters[2] = resolved.id;
    parameters[3] = canonical_url;
    parameters[4] = resolved.title;
    parameters[5] = license_field.value;
    parameters[6] = proof_field.value;
    parameters[7] = enabled_text;
    parameters[8] = interval_text;
    parameters[9] = limit_text;
    parameters[10] = auto_text;
    if (!query(database, insert_sql, 11, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube source upsert returned no ID");
        goto done;
    }
    row_id = (char *)vr_db_result_value(result, 0U, 0U, &row_id_length);
    if (row_id == NULL || row_id_length != 36U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube source upsert returned an invalid ID");
        goto done;
    }
    {
        char stable_id[37];
        memcpy(stable_id, row_id, row_id_length);
        stable_id[row_id_length] = '\0';
        vr_db_result_free(result);
        result = NULL;
        succeeded = load_source_json(database, stable_id, json, json_length, error);
    }
done:
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(type_field.owned);
    free(identifier_field.owned);
    free(url_field.owned);
    free(license_field.owned);
    free(proof_field.owned);
    free(requested_type);
    free(resolved.title);
    return succeeded;
}

static bool source_tx_query(vr_db_transaction *transaction, const char *sql,
                            int parameter_count, const char *const parameters[],
                            vr_db_result **result, vr_error *error) {
    return vr_db_transaction_query(transaction, sql, parameter_count,
                                   parameters, result, error);
}

static void uuid_compact(const char uuid[37], char compact[33]) {
    size_t input;
    size_t output = 0U;
    for (input = 0U; input < 36U; ++input)
        if (uuid[input] != '-') compact[output++] = uuid[input];
    compact[output] = '\0';
}

static bool youtube_ingest_owned(vr_db_pool *database, const char *task_uuid,
                                 bool *owned, vr_error *error) {
    static const char sql[] =
        "SELECT EXISTS(SELECT 1 FROM tasks t WHERE t.id=$1::uuid AND "
        "(t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v "
        "WHERE v.task_id=t.id)))";
    const char *parameters[1] = {task_uuid};
    vr_db_result *result = NULL;
    size_t length = 0U;
    const char *value;
    bool succeeded = false;
    *owned = false;
    if (!query(database, sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned invalid task ownership");
        goto done;
    }
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || length != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database returned invalid task ownership");
        goto done;
    }
    *owned = value[0] == 't';
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

bool vr_youtube_ingest_create_task(vr_db_pool *database,
                                   const char *video_id,
                                   const char *license, int priority,
                                   char task_uuid[37], bool *deduped,
                                   vr_error *error) {
    /* The scheduler and all YouTube intake peers lock youtube:<video_id>.
     * The subsequent dedupe lookup still takes the unprefixed platform ID. */
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('youtube:'||$1::text,0))";
    static const char existing_sql[] =
        "SELECT task_id FROM ingested_videos "
        "WHERE platform='youtube' AND source_id=$1";
    static const char task_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,"
        "origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count) "
        "VALUES($1::uuid,'youtube'::source_type,$2,$3::source_license,'created'::task_status,"
        "$4::integer,'source_scan',$5,0,'source_scan',NULL,0)";
    static const char ingested_sql[] =
        "INSERT INTO ingested_videos(id,platform,source_id,task_id,published_at) "
        "VALUES($1::uuid,'youtube',$2,$3::uuid,NULL) "
        "ON CONFLICT(platform,source_id) DO NOTHING";
    static const char owner_sql[] =
        "UPDATE tasks SET runtime_owner='rust',runtime_origin='youtube_manual' "
        "WHERE id=$1::uuid";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char insert_uuid[37];
    char run_uuid[37];
    char run_compact[33];
    char source_url[96];
    const char *parameters[5];
    char priority_text[16];
    unsigned long inserted = 0UL;
    bool succeeded = false;
    *deduped = false;
    task_uuid[0] = '\0';
    if (!make_uuid(task_uuid, error) || !make_uuid(insert_uuid, error) ||
        !make_uuid(run_uuid, error)) goto done;
    uuid_compact(run_uuid, run_compact);
    (void)snprintf(source_url, sizeof(source_url),
                   "https://www.youtube.com/watch?v=%s", video_id);
    (void)snprintf(priority_text, sizeof(priority_text), "%d", priority);
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    parameters[0] = video_id;
    if (!source_tx_query(transaction, advisory_sql, 1, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!source_tx_query(transaction, existing_sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 0U) {
        size_t length = 0U;
        const char *existing = vr_db_result_value(result, 0U, 0U, &length);
        if (existing == NULL || length != 36U) {
            vr_error_set(error, VR_ERROR_INTERNAL, "database returned an invalid ingested task ID");
            goto done;
        }
        memcpy(task_uuid, existing, length);
        task_uuid[length] = '\0';
        vr_db_result_free(result);
        result = NULL;
        if (!vr_db_transaction_commit(transaction, error)) {
            transaction = NULL;
            goto done;
        }
        transaction = NULL;
        *deduped = true;
        succeeded = true;
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = task_uuid;
    parameters[1] = source_url;
    parameters[2] = license;
    parameters[3] = priority_text;
    parameters[4] = run_compact;
    if (!source_tx_query(transaction, task_sql, 5, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = insert_uuid;
    parameters[1] = video_id;
    parameters[2] = task_uuid;
    if (!source_tx_query(transaction, ingested_sql, 3, parameters, &result, error) ||
        !vr_db_result_affected_rows(result, &inserted)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (inserted != 1UL) {
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        parameters[0] = video_id;
        if (!query(database, existing_sql, 1, parameters, &result, error)) goto done;
        if (vr_db_result_rows(result) != 1U) {
            vr_error_set(error, VR_ERROR_INTERNAL, "YouTube ingest dedupe winner disappeared");
            goto done;
        }
        {
            size_t length = 0U;
            const char *existing = vr_db_result_value(result, 0U, 0U, &length);
            if (existing == NULL || length != 36U) {
                vr_error_set(error, VR_ERROR_INTERNAL,
                             "database returned an invalid ingested task ID");
                goto done;
            }
            memcpy(task_uuid, existing, length);
            task_uuid[length] = '\0';
        }
        *deduped = true;
        succeeded = true;
        goto done;
    }
    parameters[0] = task_uuid;
    if (!source_tx_query(transaction, owner_sql, 1, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = true;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_crypto_clear(run_compact, sizeof(run_compact));
    vr_crypto_clear(run_uuid, sizeof(run_uuid));
    if (!succeeded) task_uuid[0] = '\0';
    return succeeded;
}

static bool scan_epoch_text(int64_t epoch, uint32_t nanoseconds, char output[32]) {
    time_t value = (time_t)epoch;
    struct tm converted;
    size_t length;
    int written;
    if ((int64_t)value != epoch || gmtime_r(&value, &converted) == NULL) return false;
    length = strftime(output, 32U, "%Y-%m-%dT%H:%M:%S", &converted);
    if (length == 0U) return false;
    if (nanoseconds != 0U)
        written = snprintf(output + length, 32U - length, ".%09uZ", nanoseconds);
    else
        written = snprintf(output + length, 32U - length, "Z");
    return written > 0 && (size_t)written < 32U - length;
}

static bool subscription_timeout(vr_db_transaction *tx,vr_error *error){
    vr_db_result *r=NULL;
    bool ok=source_tx_query(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&r,error);
    vr_db_result_free(r);return ok;
}

typedef struct {
    const atomic_bool *stop;
    bool default_direct;
    const vr_subscription_worker *flat;
    bool compatibility;
} subscription_direct_guard;
static bool flat_environment(const vr_subscription_worker *w);

static bool subscription_active(const atomic_bool *c){return !c||!atomic_load(c);}

/* A pool may have a repeatable-read default. Never project an old snapshot
 * after waiting for a concurrent settings writer (or intake advisory lock). */
static bool subscription_write_setup(vr_db_transaction *tx,const subscription_direct_guard *guard,vr_error *e){
    if(!subscription_timeout(tx,e))return false;
    if(!guard)return true;
    vr_db_result *r=NULL;
    bool ok=source_tx_query(tx,"SET TRANSACTION ISOLATION LEVEL READ COMMITTED",0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}

/* Project only the effective mode, never a URL or credential. Include pause
 * at the claim boundary only, like the outer Rust loop. A settings writer
 * takes RowExclusiveLock: SHARE protects even the absent/default settings
 * row through a short write, with no lock retained across provider I/O. */
static vr_subscription_scope_result subscription_scope_read(vr_db_transaction *tx,
    const subscription_direct_guard *guard,bool check_pause,bool lock,bool *initial_compatibility,vr_error *e){
    static const char sql[]="SELECT COALESCE((SELECT CASE"
        " WHEN jsonb_typeof(value_json)<>'object' OR NOT (value_json ? 'proxy') THEN 'fallback'"
        " WHEN jsonb_typeof(value_json->'proxy')<>'string' THEN 'direct'"
        " WHEN btrim(value_json->>'proxy',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')='' THEN 'direct'"
        " ELSE 'proxy' END FROM app_settings WHERE key='youtube.settings'),'fallback'),"
        " $1::boolean AND COALESCE((SELECT value_json->'paused'='true'::jsonb"
        " FROM app_settings WHERE key='workflow.global_pause'),false),"
        /* A single snapshot for proxy and flat mode. No secret or custom
         * extractor value leaves PG, even when cookies are disabled. */
        " CASE WHEN $2::boolean THEN COALESCE((SELECT CASE WHEN"
        " jsonb_typeof(value_json) IS DISTINCT FROM 'object' THEN 'held'"
        " WHEN (value_json - ARRAY['proxy','cookies_enabled',"
        " 'compatibility_mode_enabled','parallel_download_enabled','parallel_download_connections',"
        " 'home_scan_enabled','home_scan_interval_minutes','home_scan_limit','home_scan_long_videos_only',"
        " 'home_scan_min_duration_seconds'])='{}'::jsonb"
        " AND COALESCE(jsonb_typeof(value_json->'proxy'),'null') IN ('string','null')"
        " AND COALESCE(value_json->'cookies_enabled','false'::jsonb)='false'::jsonb"
        " AND COALESCE(jsonb_typeof(value_json->'parallel_download_enabled'),'boolean')='boolean'"
        " AND COALESCE((value_json->'parallel_download_connections')::text,'8') ~ '^([1-9]|1[0-6])$'"
        " AND COALESCE(jsonb_typeof(value_json->'compatibility_mode_enabled'),'boolean')='boolean'"
        " THEN COALESCE(value_json->>'compatibility_mode_enabled','false') ELSE 'held' END"
        " FROM app_settings WHERE key='youtube.settings'),'false') END";
    vr_db_result *r=NULL;
    vr_subscription_scope_result status=VR_SUB_SCOPE_ERROR;
    if(!subscription_active(guard->stop))return VR_SUB_SCOPE_HELD;
    if(lock){
        if(!source_tx_query(tx,"LOCK TABLE app_settings IN SHARE MODE",0,NULL,&r,e))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!source_tx_query(tx,sql,2,(const char *const[]){check_pause?"true":"false",guard->flat?"true":"false"},&r,e)||
       vr_db_result_rows(r)!=1U)goto done;
    if(!subscription_active(guard->stop)){status=VR_SUB_SCOPE_HELD;goto done;}
    const char *mode=vr_db_result_value(r,0U,0U,NULL),*paused=vr_db_result_value(r,0U,1U,NULL);
    if(!mode||!paused||(strcmp(paused,"t")&&strcmp(paused,"f")))goto done;
    if(!strcmp(paused,"t"))status=VR_SUB_SCOPE_PAUSED;
    else if(!strcmp(mode,"direct"))status=VR_SUB_SCOPE_READY;
    else if(!strcmp(mode,"proxy"))status=VR_SUB_SCOPE_PROXY;
    else if(!strcmp(mode,"fallback"))status=guard->default_direct?VR_SUB_SCOPE_READY:VR_SUB_SCOPE_PROXY;
    if(status==VR_SUB_SCOPE_READY&&guard->flat){
        const char *compatibility=vr_db_result_value(r,0U,2U,NULL);
        if(!compatibility||(strcmp(compatibility,"true")&&strcmp(compatibility,"false"))||
           !flat_environment(guard->flat))status=VR_SUB_SCOPE_HELD;
        else {
            bool enabled=!strcmp(compatibility,"true");
            if(initial_compatibility)*initial_compatibility=enabled;
            else if(guard->compatibility!=enabled)status=VR_SUB_SCOPE_HELD;
        }
    }
done:
    vr_db_result_free(r);
    if(status==VR_SUB_SCOPE_ERROR&&e->code==VR_ERROR_NONE)
        vr_error_set(e,VR_ERROR_INTERNAL,"YouTube subscription settings read failed");
    return status;
}

static bool subscription_effect_scope(vr_db_transaction *tx,const subscription_direct_guard *guard,vr_error *e){
    if(!guard)return true;
    if(subscription_scope_read(tx,guard,false,true,NULL,e)==VR_SUB_SCOPE_READY)return true;
    if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube subscription write scope held");
    return false;
}
static bool subscription_required_row(bool strict,vr_db_result *r,vr_error *error){
    if(!strict)return true;
    unsigned long affected=0;
    if(!vr_db_result_affected_rows(r,&affected)||affected!=1UL){
        vr_error_set(error,VR_ERROR_INTERNAL,"YouTube subscription intake required row not persisted");
        return false;
    }
    return true;
}
static bool scan_create_task(vr_db_pool *database, const char *source_uuid,
                             const char *lease_token, const char *video_id,
                             const char *license, const char *proof_url,
                             bool auto_process, bool has_published_at,
                             int64_t published_at, uint32_t published_nanoseconds,
                             bool *duplicate,
                             char task_uuid[37], char workflow_uuid[37],
                             bool *workflow_started, char **start_error,
                             bool strict_due,const char *exact_type,const char *exact_id,
                             const subscription_direct_guard *guard,vr_error *error) {
    /* The scheduler and all YouTube intake peers lock youtube:<video_id>.
     * The subsequent dedupe lookup still takes the unprefixed platform ID. */
    static const char advisory_sql[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('youtube:'||$1::text,0))";
    static const char lease_sql[] =
        "SELECT id FROM youtube_sources WHERE id=$1::uuid AND scan_lock_owner=$2 "
        "AND scan_lock_until>clock_timestamp() FOR UPDATE";
    static const char strict_lease_sql[] =
        "SELECT id FROM youtube_sources WHERE id=$1::uuid AND scan_lock_owner=$2"
        " AND isfinite(scan_lock_until) AND scan_lock_until>clock_timestamp()"
        " AND ($3::text IS NULL OR (enabled AND source_type::text=$3 AND source_id=$4)) FOR UPDATE";
    const char *lease_check=strict_due?strict_lease_sql:lease_sql;
    const char *lease_params[]={source_uuid,lease_token,exact_type,exact_id};
    static const char existing_sql[] =
        "SELECT task_id FROM ingested_videos WHERE platform='youtube' AND source_id=$1";
    static const char task_sql[] =
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,"
        "origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count) "
        "VALUES($1,'youtube'::source_type,$2,$3::source_license,'ingested'::task_status,0,"
        "$4,$5,0,$6,$7,0)";
    static const char ingest_sql[] =
        "INSERT INTO ingested_videos(id,platform,source_id,task_id,published_at) "
        "VALUES($1::uuid,'youtube',$2,$3::uuid,$4::timestamptz) "
        "ON CONFLICT(platform,source_id) DO NOTHING";
    static const char owner_sql[] =
        "UPDATE tasks SET runtime_owner='rust',runtime_origin=$2 WHERE id=$1::uuid";
    static const char savepoint_sql[] = "SAVEPOINT scan_enqueue";
    static const char rollback_sql[] = "ROLLBACK TO SAVEPOINT scan_enqueue";
    static const char release_sql[] = "RELEASE SAVEPOINT scan_enqueue";
    static const char workflow_sql[] =
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
        "VALUES($1::uuid,$2::uuid,1,'running','download',$3::jsonb)";
    static const char inbox_sql[] =
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
        "request_json,max_attempts,runtime_engine) "
        "VALUES($1::uuid,$2::uuid,$3::uuid,'download',1,$4,'{}'::jsonb,4,'rust-v2') "
        "ON CONFLICT(operation_key) DO NOTHING";
    static const char event_sql[] =
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
        "VALUES($1::uuid,$2::uuid,NULL,'workflow.started',$3::jsonb)";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    char insert_uuid[37];
    char run_uuid[37];
    char run_compact[33];
    char created_by[96];
    char source_url[96];
    char operation_key[96];
    char event_json[96];
    char published_text[32];
    const char *parameters[7];
    unsigned long inserted = 0UL;
    bool succeeded = false;
    bool enqueue_failed = false;
    *duplicate = false;
    *workflow_started = false;
    *start_error = NULL;
    task_uuid[0] = '\0';
    workflow_uuid[0] = '\0';
    (void)snprintf(source_url, sizeof(source_url),
                   "https://www.youtube.com/watch?v=%s", video_id);
    if (!make_uuid(task_uuid, error) || !make_uuid(workflow_uuid, error) ||
        !make_uuid(insert_uuid, error) || !make_uuid(run_uuid, error)) return false;
    uuid_compact(run_uuid, run_compact);
    if (auto_process)
        (void)snprintf(created_by, sizeof(created_by),
                       "auto_youtube;auto_publish=;run_id=%s", run_compact);
    if (has_published_at &&
        !scan_epoch_text(published_at, published_nanoseconds, published_text)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube publication date");
        goto done;
    }
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if(strict_due&&!subscription_write_setup(transaction,guard,error))goto done;
    /* Lock the same identity for both manually and periodically claimed
     * sources before checking the lease and dedupe ledger. */
    parameters[0] = video_id;
    if (!source_tx_query(transaction, advisory_sql, 1, parameters, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if(!subscription_effect_scope(transaction,guard,error))goto done;
    if (!source_tx_query(transaction,lease_check,strict_due?4:2,lease_params,&result,error))goto done;
    if (vr_db_result_rows(result) == 0U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube source scan lease lost");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = video_id;
    if (!source_tx_query(transaction, existing_sql, 1, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 0U) {
        vr_db_result_free(result);
        result = NULL;
        if(guard&&!subscription_active(guard->stop))goto done;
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
    parameters[0] = task_uuid;
    parameters[1] = source_url;
    parameters[2] = license;
    parameters[3] = auto_process ? "auto_youtube" : NULL;
    parameters[4] = auto_process ? run_compact : NULL;
    parameters[5] = auto_process ? created_by : NULL;
    parameters[6] = proof_url;
    if (!source_tx_query(transaction, task_sql, 7, parameters, &result, error)||
        !subscription_required_row(strict_due,result,error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    parameters[0] = insert_uuid;
    parameters[1] = video_id;
    parameters[2] = task_uuid;
    parameters[3] = has_published_at ? published_text : NULL;
    if (!source_tx_query(transaction, ingest_sql, 4, parameters, &result, error) ||
        !vr_db_result_affected_rows(result, &inserted)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (inserted != 1UL) {
        vr_db_transaction_rollback(transaction);
        transaction = NULL;
        if(strict_due){
            /* Losing uniqueness transaction rolled back; confirm actual winner
             * and still-held owner before reporting duplicate. */
            if(!vr_db_transaction_begin(database,&transaction,error)||!subscription_timeout(transaction,error)||
               !source_tx_query(transaction,lease_check,4,lease_params,&result,error)||
               vr_db_result_rows(result)!=1U)goto done;
            vr_db_result_free(result);result=NULL;
            if(!source_tx_query(transaction,existing_sql,1,(const char *const[]){video_id},&result,error)||
               vr_db_result_rows(result)!=1U)goto done;
            vr_db_result_free(result);result=NULL;
            vr_db_transaction_rollback(transaction);transaction=NULL;
        }
        *duplicate = true;
        succeeded = true;
        goto done;
    }
    parameters[0] = task_uuid;
    parameters[1] = auto_process ? "youtube_auto" : "youtube_manual";
    if (!source_tx_query(transaction, owner_sql, 2, parameters, &result, error)||
        !subscription_required_row(strict_due,result,error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (auto_process) {
        static const char workflow_configuration[] = "{\"legacy_auto_runtime_profile\":true}";
        if (!source_tx_query(transaction, savepoint_sql, 0, NULL, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
        parameters[0] = workflow_uuid;
        parameters[1] = task_uuid;
        parameters[2] = workflow_configuration;
        if (!source_tx_query(transaction, workflow_sql, 3, parameters, &result, error)||
            !subscription_required_row(strict_due,result,error)) {
            enqueue_failed = true;
        } else {
            vr_db_result_free(result);
            result = NULL;
        }
        if (!enqueue_failed) {
            (void)snprintf(operation_key, sizeof(operation_key),
                           "vr2:%s:download:1", workflow_uuid);
            if (!make_uuid(insert_uuid, error)) goto done;
            parameters[0] = insert_uuid;
            parameters[1] = workflow_uuid;
            parameters[2] = task_uuid;
            parameters[3] = operation_key;
            if (!source_tx_query(transaction, inbox_sql, 4, parameters, &result, error)||
            !subscription_required_row(strict_due,result,error)) {
                enqueue_failed = true;
            } else {
                vr_db_result_free(result);
                result = NULL;
            }
        }
        if (!enqueue_failed) {
            if (!make_uuid(insert_uuid, error)) goto done;
            (void)snprintf(event_json, sizeof(event_json),
                           "{\"generation\":1,\"video_id\":\"%s\"}", video_id);
            parameters[0] = insert_uuid;
            parameters[1] = workflow_uuid;
            parameters[2] = event_json;
            if (!source_tx_query(transaction, event_sql, 3, parameters, &result, error)||
            !subscription_required_row(strict_due,result,error)) {
                enqueue_failed = true;
            } else {
                vr_db_result_free(result);
                result = NULL;
            }
        }
        if (enqueue_failed) {
            if(strict_due){vr_db_result_free(result);result=NULL;}
            char message[sizeof(error->message)];
            (void)snprintf(message, sizeof(message), "%s", error->message);
            if (!source_tx_query(transaction, rollback_sql, 0, NULL, &result, error)) goto done;
            vr_db_result_free(result);
            result = NULL;
            if (!source_tx_query(transaction, release_sql, 0, NULL, &result, error)) goto done;
            vr_db_result_free(result);
            result = NULL;
            *start_error = strdup(message);
            if (*start_error == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to preserve YouTube pipeline enqueue error");
                goto done;
            }
        } else {
            if (!source_tx_query(transaction, release_sql, 0, NULL, &result, error)) goto done;
            vr_db_result_free(result);
            result = NULL;
            *workflow_started = true;
        }
    }
    if(strict_due){
        if(!source_tx_query(transaction,lease_check,4,lease_params,&result,error))goto done;
        if(vr_db_result_rows(result)!=1U){
            vr_error_set(error,VR_ERROR_CONFLICT,"YouTube source scan lease lost");goto done;
        }
        vr_db_result_free(result);result=NULL;
    }
    if(guard&&!subscription_active(guard->stop))goto done;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = true;
done:
    if (result != NULL) vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    if (!succeeded) {
        free(*start_error);
        *start_error = NULL;
    }
    vr_crypto_clear(run_compact, sizeof(run_compact));
    vr_crypto_clear(run_uuid, sizeof(run_uuid));
    return succeeded;
}

typedef struct {
    vr_db_pool *database;
    char source_uuid[37];
    char token[37];
    int64_t ttl_seconds;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t thread;
    bool stopping;
    bool lost;
    bool started;
} vr_source_scan_lease;

static int64_t source_scan_ttl(void) {
    const char *raw = getenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS");
    char *end = NULL;
    long long value;
    if (raw == NULL) return 900;
    errno = 0;
    value = strtoll(raw, &end, 10);
    if (errno == ERANGE || end == raw || end == NULL || *end != '\0') return 900;
    return value < 60 ? 60 : (int64_t)value;
}

static bool source_scan_renew(vr_source_scan_lease *lease) {
    static const char sql[] =
        "UPDATE youtube_sources SET scan_lock_until=now()+($3::bigint*interval '1 second') "
        "WHERE id=$1::uuid AND scan_lock_owner=$2 AND scan_lock_until>now()";
    char ttl[32];
    const char *parameters[3];
    vr_db_result *result = NULL;
    vr_error error;
    unsigned long rows = 0UL;
    bool renewed = false;
    (void)snprintf(ttl, sizeof(ttl), "%lld", (long long)lease->ttl_seconds);
    parameters[0] = lease->source_uuid;
    parameters[1] = lease->token;
    parameters[2] = ttl;
    if (query(lease->database, sql, 3, parameters, &result, &error) &&
        vr_db_result_affected_rows(result, &rows) && rows == 1UL) renewed = true;
    vr_db_result_free(result);
    return renewed;
}

static void *source_scan_heartbeat(void *context) {
    vr_source_scan_lease *lease = context;
    int64_t seconds = lease->ttl_seconds / 3;
    if (seconds < 15) seconds = 15;
    if (seconds > 60) seconds = 60;
    for (;;) {
        struct timespec wake;
        int wait_result = 0;
        (void)clock_gettime(CLOCK_REALTIME, &wake);
        wake.tv_sec += (time_t)seconds;
        (void)pthread_mutex_lock(&lease->mutex);
        while (!lease->stopping && wait_result != ETIMEDOUT)
            wait_result = pthread_cond_timedwait(&lease->condition, &lease->mutex, &wake);
        if (lease->stopping) {
            (void)pthread_mutex_unlock(&lease->mutex);
            break;
        }
        (void)pthread_mutex_unlock(&lease->mutex);
        if (!source_scan_renew(lease)) {
            (void)pthread_mutex_lock(&lease->mutex);
            lease->lost = true;
            (void)pthread_mutex_unlock(&lease->mutex);
            break;
        }
    }
    return NULL;
}

static bool source_scan_heartbeat_start(vr_source_scan_lease *lease,
                                        vr_db_pool *database,
                                        const char *source_uuid,
                                        const char *token, int64_t ttl,
                                        vr_error *error) {
    int result;
    memset(lease, 0, sizeof(*lease));
    lease->database = database;
    lease->ttl_seconds = ttl;
    (void)snprintf(lease->source_uuid, sizeof(lease->source_uuid), "%s", source_uuid);
    (void)snprintf(lease->token, sizeof(lease->token), "%s", token);
    result = pthread_mutex_init(&lease->mutex, NULL);
    if (result != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize YouTube scan lease heartbeat");
        return false;
    }
    result = pthread_cond_init(&lease->condition, NULL);
    if (result != 0) {
        (void)pthread_mutex_destroy(&lease->mutex);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to initialize YouTube scan lease heartbeat");
        return false;
    }
    result = pthread_create(&lease->thread, NULL, source_scan_heartbeat, lease);
    if (result != 0) {
        (void)pthread_cond_destroy(&lease->condition);
        (void)pthread_mutex_destroy(&lease->mutex);
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start YouTube scan lease heartbeat");
        return false;
    }
    lease->started = true;
    return true;
}

static bool source_scan_heartbeat_stop(vr_source_scan_lease *lease) {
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

static bool source_scan_finish(vr_db_pool *database, const char *source_uuid,
                               const char *token, bool feed_completed,
                               size_t discovered, size_t created,
                               size_t duplicates, size_t pipelines,
                               const char *scan_error,bool strict_due,
                               const char *exact_type,const char *exact_id,
                               const subscription_direct_guard *guard,vr_error *error) {
    static const char sql[] =
        "UPDATE youtube_sources SET last_scan_finished_at=now(),"
        "last_scan_discovered_count=CASE WHEN $8::boolean THEN $1::integer ELSE last_scan_discovered_count END,"
        "last_scan_created_count=CASE WHEN $8::boolean THEN $2::integer ELSE last_scan_created_count END,"
        "last_scan_skipped_duplicates=CASE WHEN $8::boolean THEN $3::integer ELSE last_scan_skipped_duplicates END,"
        "last_scan_started_pipeline_count=CASE WHEN $8::boolean THEN $4::integer ELSE last_scan_started_pipeline_count END,"
        "last_scan_error=$5,last_nonempty_scan_finished_at=CASE WHEN $8::boolean AND $1::integer>0 THEN now() "
        "ELSE COALESCE(last_nonempty_scan_finished_at,CASE WHEN last_scan_discovered_count>0 THEN last_scan_finished_at END) END,"
        "last_nonempty_discovered_count=CASE WHEN $8::boolean AND $1::integer>0 THEN $1::integer "
        "WHEN last_nonempty_scan_finished_at IS NULL AND last_scan_discovered_count>0 THEN last_scan_discovered_count "
        "ELSE last_nonempty_discovered_count END,total_scan_count=COALESCE(total_scan_count,0)+"
        "CASE WHEN $8::boolean AND $5::text IS NULL THEN 1 ELSE 0 END,total_failed_scan_count=COALESCE(total_failed_scan_count,0)+"
        "CASE WHEN $5::text IS NULL THEN 0 ELSE 1 END,total_created_count=COALESCE(total_created_count,0)+$2::integer,"
        "total_started_pipeline_count=COALESCE(total_started_pipeline_count,0)+$4::integer,"
        "scan_lock_owner=NULL,scan_lock_until=NULL,updated_at=now() WHERE id=$6::uuid AND scan_lock_owner=$7"
        " AND ($9::text IS NULL OR (enabled AND source_type::text=$9 AND source_id=$10"
        " AND isfinite(scan_lock_until) AND scan_lock_until>clock_timestamp()))";
    char discovered_text[32], created_text[32], duplicates_text[32], pipelines_text[32];
    const char *parameters[10];
    vr_db_result *result = NULL;
    vr_db_transaction *tx=NULL;
    unsigned long rows = 0UL;
    bool succeeded = false;
    (void)snprintf(discovered_text, sizeof(discovered_text), "%zu", discovered);
    (void)snprintf(created_text, sizeof(created_text), "%zu", created);
    (void)snprintf(duplicates_text, sizeof(duplicates_text), "%zu", duplicates);
    (void)snprintf(pipelines_text, sizeof(pipelines_text), "%zu", pipelines);
    parameters[0] = discovered_text;
    parameters[1] = created_text;
    parameters[2] = duplicates_text;
    parameters[3] = pipelines_text;
    parameters[4] = scan_error;
    parameters[5] = source_uuid;
    parameters[6] = token;
    parameters[7] = feed_completed ? "true" : "false";
    parameters[8] = exact_type;
    parameters[9] = exact_id;
    if(strict_due){
        if(!vr_db_transaction_begin(database,&tx,error)||!subscription_write_setup(tx,guard,error)||
           !subscription_effect_scope(tx,guard,error)||
           !source_tx_query(tx,sql,10,parameters,&result,error))goto done;
    }else if(!query(database,sql,10,parameters,&result,error))goto done;
    if(!vr_db_result_affected_rows(result,&rows))goto done;
    if (rows != 1UL) {
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube source scan lease lost before finish");
        goto done;
    }
    if(guard&&!subscription_active(guard->stop))goto done;
    if(tx){if(!vr_db_transaction_commit(tx,error)){tx=NULL;goto done;}tx=NULL;}
    succeeded = true;
done:
    vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
    return succeeded;
}

static bool intake_checkpoint(vr_youtube_subscription_due *claim, const atomic_bool *cancel, vr_error *error);

static bool source_scan_mark_existing(vr_db_pool *database, vr_scan_feed *feed,
                                      vr_youtube_subscription_due *claim,const atomic_bool *cancel,vr_error *error) {
    static const char sql_prefix[] =
        "SELECT source_id FROM ingested_videos WHERE platform='youtube' AND source_id IN (";
    size_t start;
    for (start = 0U; start < feed->count; start += 500U) {
        /* Never renew from inside a transaction: the worker may have just one connection. */
        if (!intake_checkpoint(claim, cancel, error)) return false;
        const size_t count = feed->count - start < 500U ? feed->count - start : 500U;
        const size_t sql_capacity = sizeof(sql_prefix) + count * 6U;
        char *sql = malloc(sql_capacity);
        const char **parameters = calloc(count, sizeof(*parameters));
        size_t position;
        size_t index;
        vr_db_result *result = NULL;
        vr_db_transaction *tx=NULL;
        bool succeeded = false;
        if (sql == NULL || parameters == NULL) {
            free(sql);
            free(parameters);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to allocate YouTube scan dedupe query");
            return false;
        }
        memcpy(sql, sql_prefix, sizeof(sql_prefix));
        position = sizeof(sql_prefix) - 1U;
        for (index = 0U; index < count; ++index) {
            int written;
            written = snprintf(sql + position, sql_capacity - position,
                               "%s$%zu", index == 0U ? "" : ",", index + 1U);
            if (written < 0 || (size_t)written >= sql_capacity - position) goto done;
            position += (size_t)written;
            parameters[index] = feed->items[start + index].id;
        }
        if (position + 2U >= sql_capacity) goto done;
        memcpy(sql + position, ")", 2U);
        if(claim){
            if(!vr_db_transaction_begin(database,&tx,error)||!subscription_timeout(tx,error)||
               !source_tx_query(tx,sql,(int)count,parameters,&result,error))goto done;
        }else if(!query(database,sql,(int)count,parameters,&result,error))goto done;
        for (index = 0U; index < vr_db_result_rows(result); ++index) {
            size_t length = 0U;
            const char *value = vr_db_result_value(result, index, 0U, &length);
            char id[12];
            vr_scan_video *item;
            if (value == NULL || length != 11U) continue;
            memcpy(id, value, 11U);
            id[11] = '\0';
            item = scan_feed_find(feed, id);
            if (item != NULL) item->ingested = true;
        }
        succeeded = true;
done:
        if (!succeeded && error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to build YouTube scan dedupe query");
        vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
        free(sql);
        free(parameters);
        if (!succeeded) return false;
    }
    return true;
}

static bool source_scan_response(size_t discovered, size_t duplicates,
                                 char *const *created, size_t created_count,
                                 char *const *started, size_t started_count,
                                 char **json, size_t *json_length,
                                 vr_error *error) {
    vr_json_document *document = NULL;
    const char **created_values = NULL;
    const char **started_values = NULL;
    size_t *created_lengths = NULL;
    size_t *started_lengths = NULL;
    size_t index;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    created_values = calloc(created_count == 0U ? 1U : created_count, sizeof(*created_values));
    started_values = calloc(started_count == 0U ? 1U : started_count, sizeof(*started_values));
    created_lengths = calloc(created_count == 0U ? 1U : created_count, sizeof(*created_lengths));
    started_lengths = calloc(started_count == 0U ? 1U : started_count, sizeof(*started_lengths));
    if (created_values == NULL || started_values == NULL || created_lengths == NULL ||
        started_lengths == NULL || !vr_json_parse("{}", 2U, 2U, &document, error)) goto done;
    for (index = 0U; index < created_count; ++index) {
        created_values[index] = created[index];
        created_lengths[index] = strlen(created[index]);
    }
    for (index = 0U; index < started_count; ++index) {
        started_values[index] = started[index];
        started_lengths[index] = strlen(started[index]);
    }
    if (!vr_json_object_set_i64(document, "discovered_count", (int64_t)discovered, error) ||
        !vr_json_object_set_i64(document, "skipped_duplicates", (int64_t)duplicates, error) ||
        !vr_json_object_set_string_array(document, "created_task_ids", created_values,
                                         created_lengths, created_count, error) ||
        !vr_json_object_set_string_array(document, "started_pipeline_job_ids", started_values,
                                         started_lengths, started_count, error) ||
        !vr_json_write(document, json, json_length, error)) goto done;
    succeeded = true;
done:
    free(created_values);
    free(started_values);
    free(created_lengths);
    free(started_lengths);
    vr_json_document_free(document);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

static bool source_scan_id_valid(const char *type, const char *id, size_t length) {
    size_t index;
    if ((strcmp(type, "channel") != 0 && strcmp(type, "playlist") != 0) ||
        length < 8U || length > 128U) return false;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)id[index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'_' || byte == (unsigned char)'-')) return false;
    }
    return true;
}

/* Shared exact physical force claim predicate; V1 return projection unchanged. */
#define VR_YOUTUBE_FORCE_CLAIM_SQL \
    "UPDATE youtube_sources SET scan_lock_owner=$1," \
    "scan_lock_until=now()+($3::bigint*interval '1 second'),last_scan_started_at=now()," \
    "last_scan_error=NULL,updated_at=now() WHERE id=$2::uuid AND " \
    "(scan_lock_until IS NULL OR scan_lock_until<now()) RETURNING "
static bool source_scan_claim(vr_db_pool *database, const char *source_uuid,
                              char token[37], int64_t ttl, char **started_at,
                              vr_error *error) {
    static const char sql[] =
        VR_YOUTUBE_FORCE_CLAIM_SQL
        "to_char(last_scan_started_at AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||"
        " CASE WHEN to_char(last_scan_started_at AT TIME ZONE 'UTC','US')='000000' THEN ''"
        " WHEN right(to_char(last_scan_started_at AT TIME ZONE 'UTC','US'),3)='000'"
        " THEN '.'||left(to_char(last_scan_started_at AT TIME ZONE 'UTC','US'),3)"
        " ELSE '.'||to_char(last_scan_started_at AT TIME ZONE 'UTC','US') END||'Z'";
    char ttl_text[32];
    const char *parameters[3];
    vr_db_result *result = NULL;
    bool succeeded = false;
    if (started_at != NULL) *started_at = NULL;
    if (!make_uuid(token, error)) return false;
    (void)snprintf(ttl_text, sizeof(ttl_text), "%lld", (long long)ttl);
    parameters[0] = token;
    parameters[1] = source_uuid;
    parameters[2] = ttl_text;
    if (!query(database, sql, 3, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "source is missing or already being scanned");
        goto done;
    }
    if (started_at != NULL && !copy_result_text(result, 0U, 0U, started_at, error))
        goto done;
    succeeded = true;
done:
    vr_db_result_free(result);
    return succeeded;
}

static bool source_scan_execute(vr_db_pool *database, const vr_config *config,
                                const char *source_uuid,
                                bool has_limit_override, int64_t limit_override,
                                bool has_auto_override, bool auto_override,
                                bool has_since, int64_t since,
                                uint32_t since_nanoseconds,
                                const char *claimed_token,
                                char **json, size_t *json_length,
                                vr_error *error) {
    static const char source_sql[] =
        "SELECT source_type::text,source_id,license::text,proof_url,scan_limit,auto_process "
        "FROM youtube_sources WHERE id=$1::uuid AND scan_lock_owner=$2 "
        "AND scan_lock_until>now()";
    char token[37] = {0};
    char *source_type = NULL;
    char *source_id = NULL;
    char *license = NULL;
    char *proof_url = NULL;
    char *stored_limit_text = NULL;
    char *stored_auto_text = NULL;
    char *cookies = NULL;
    size_t cookies_length = 0U;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    char *cookie_path = NULL;
    char *temporary_cookie_path = NULL;
    vr_db_result *source = NULL;
    vr_scan_feed feed = {0};
    vr_source_scan_lease lease;
    char **created = NULL;
    char **started = NULL;
    size_t created_count = 0U;
    size_t started_count = 0U;
    size_t discovered = 0U;
    size_t duplicates = 0U;
    size_t pipelines = 0U;
    size_t selected_count = 0U;
    int64_t limit = 20;
    bool auto_process = true;
    bool cookies_enabled = false;
    bool compatibility = false;
    bool heartbeat_started = false;
    bool feed_completed = false;
    bool fetched_any = false;
    bool succeeded = false;
    bool lease_lost = false;
    bool operation_failed = false;
    char *pipeline_error = NULL;
    char scan_error[1001];
    vr_error operation_error;
    char feed_urls[2][256];
    size_t feed_url_count = 0U;
    size_t feed_index;
    int64_t ttl = source_scan_ttl();
    const char *parameters[2];
    *json = NULL;
    *json_length = 0U;
    if (error != NULL) vr_error_clear(error);
    memset(&lease, 0, sizeof(lease));
    scan_error[0] = '\0';
    if (claimed_token == NULL) {
        if (!source_scan_claim(database, source_uuid, token, ttl, NULL, error)) goto done;
    } else {
        (void)snprintf(token, sizeof(token), "%s", claimed_token);
    }
    parameters[0] = source_uuid;
    parameters[1] = token;
    if (!query(database, source_sql, 2, parameters, &source, error)) goto done;
    if (vr_db_result_rows(source) != 1U ||
        !copy_result_text(source, 0U, 0U, &source_type, error) ||
        !copy_result_text(source, 0U, 1U, &source_id, error) ||
        !copy_result_text(source, 0U, 2U, &license, error) ||
        !copy_result_text(source, 0U, 3U, &proof_url, error) ||
        !copy_result_text(source, 0U, 4U, &stored_limit_text, error) ||
        !copy_result_text(source, 0U, 5U, &stored_auto_text, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_CONFLICT, "YouTube source scan claim expired");
        goto done;
    }
    vr_db_result_free(source);
    source = NULL;
    if (!source_type || (strcmp(source_type,"channel") && strcmp(source_type,"playlist"))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source type must be channel or playlist");
        goto done;
    }
    if (!source_id || !source_scan_id_valid(source_type, source_id, strlen(source_id))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source ID malformed");
        goto done;
    }
    if (!valid_license(license)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported source license");
        goto done;
    }
    if (stored_limit_text != NULL) {
        char *end = NULL;
        long parsed = strtol(stored_limit_text, &end, 10);
        if (end != stored_limit_text && end != NULL && *end == '\0') limit = parsed;
    }
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    if (has_limit_override) limit = limit_override;
    if (stored_auto_text != NULL)
        auto_process = strcmp(stored_auto_text, "t") == 0 || strcmp(stored_auto_text, "true") == 0;
    if (has_auto_override) auto_process = auto_override;
    if (strcmp(source_type, "channel") == 0) {
        (void)snprintf(feed_urls[0], sizeof(feed_urls[0]),
                       "https://www.youtube.com/channel/%s/videos", source_id);
        (void)snprintf(feed_urls[1], sizeof(feed_urls[1]),
                       "https://www.youtube.com/channel/%s/shorts", source_id);
        feed_url_count = 2U;
    } else {
        (void)snprintf(feed_urls[0], sizeof(feed_urls[0]),
                       "https://www.youtube.com/playlist?list=%s", source_id);
        feed_url_count = 1U;
    }
    if (!source_scan_heartbeat_start(&lease, database, source_uuid,
                                     token, ttl, error)) goto done;
    heartbeat_started = true;
    if (!vr_settings_youtube_runtime_input_json(config, database,
                                                &cookies, &cookies_length,
                                                &proxy, &proxy_length,
                                                &cookies_enabled, &compatibility,
                                                error) ||
        !resolver_cookie_path(config, cookies_enabled, cookies, cookies_length,
                              &cookie_path, &temporary_cookie_path, error)) goto finish;
    for (feed_index = 0U; feed_index < feed_url_count; ++feed_index) {
        vr_error tab_error;
        if (scan_run_flat_feed(config, feed_urls[feed_index], proxy, cookie_path,
                               compatibility, &feed, &tab_error)) {
            fetched_any = true;
            vr_error_clear(error);
        } else {
            (void)tab_error;
            vr_error_clear(error);
        }
    }
    if (feed.count == 0U) {
        vr_error rss_error;
        if (scan_fetch_rss(source_type, source_id, proxy, &feed, &rss_error)) {
            vr_error_clear(error);
        } else if (!fetched_any) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE,
                         "all YouTube feed fetch attempts failed");
            goto finish;
        } else {
            vr_error_clear(error);
        }
    }
    if (strcmp(source_type, "channel") == 0 && feed.count > 1U) {
        qsort(feed.items, feed.count, sizeof(*feed.items), scan_video_compare);
        if (!scan_feed_resize(&feed, feed.slot_count == 0U ? 1024U : feed.slot_count, error))
            goto finish;
    }
    if (has_since) {
        size_t read_index;
        size_t write_index = 0U;
        for (read_index = 0U; read_index < feed.count; ++read_index) {
            if (!feed.items[read_index].has_published_at ||
                feed.items[read_index].published_at < since ||
                (feed.items[read_index].published_at == since &&
                 feed.items[read_index].published_nanoseconds <= since_nanoseconds))
                continue;
            if (write_index != read_index) feed.items[write_index] = feed.items[read_index];
            ++write_index;
        }
        feed.count = write_index;
        if (!scan_feed_resize(&feed, feed.slot_count == 0U ? 1024U : feed.slot_count, error))
            goto finish;
    }
    feed_completed = true;
    discovered = feed.count;
    if (!source_scan_mark_existing(database, &feed,NULL,NULL,error)) goto finish;
    for (feed_index = 0U; feed_index < feed.count; ++feed_index)
        if (feed.items[feed_index].ingested) ++duplicates;
    created = calloc((size_t)limit, sizeof(*created));
    started = calloc((size_t)limit, sizeof(*started));
    if (created == NULL || started == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube scan response");
        goto finish;
    }
    for (feed_index = 0U; feed_index < feed.count && selected_count < (size_t)limit; ++feed_index) {
        bool duplicate;
        bool workflow_started;
        char task_uuid[37];
        char workflow_uuid[37];
        char *start_error = NULL;
        if (feed.items[feed_index].ingested) continue;
        ++selected_count;
        if (!scan_create_task(database, source_uuid, token, feed.items[feed_index].id,
                              license, proof_url, auto_process,
                              feed.items[feed_index].has_published_at,
                              feed.items[feed_index].published_at,
                              feed.items[feed_index].published_nanoseconds,
                              &duplicate, task_uuid, workflow_uuid,
                              &workflow_started, &start_error, false,NULL,NULL,NULL,error)) {
            free(start_error);
            goto finish;
        }
        if (duplicate) {
            ++duplicates;
        } else {
            created[created_count] = strdup(task_uuid);
            if (created[created_count] == NULL) {
                free(start_error);
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to build YouTube scan response");
                goto finish;
            }
            ++created_count;
            if (workflow_started) {
                started[started_count] = strdup(workflow_uuid);
                if (started[started_count] == NULL) {
                    free(start_error);
                    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                                 "unable to build YouTube scan response");
                    goto finish;
                }
                ++started_count;
                ++pipelines;
            }
        }
        if (start_error != NULL) {
            char annotated_error[1001];
            (void)snprintf(annotated_error, sizeof(annotated_error),
                           "%s: start pipeline failed: %s",
                           feed.items[feed_index].id, start_error);
            free(pipeline_error);
            free(start_error);
            pipeline_error = strdup(annotated_error);
            if (pipeline_error == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                             "unable to preserve YouTube pipeline enqueue error");
                goto finish;
            }
        }
    }
    vr_error_clear(error);
finish:
    if (heartbeat_started) {
        lease_lost = source_scan_heartbeat_stop(&lease);
        heartbeat_started = false;
    }
    if (lease_lost && (error == NULL || error->code == VR_ERROR_NONE))
        vr_error_set(error, VR_ERROR_CONFLICT, "YouTube source scan lease lost");
    if (error != NULL && error->code != VR_ERROR_NONE)
        (void)snprintf(scan_error, sizeof(scan_error), "%s", error->message);
    else if (pipeline_error != NULL)
        (void)snprintf(scan_error, sizeof(scan_error), "%s", pipeline_error);
    if (error != NULL && error->code != VR_ERROR_NONE) {
        operation_error = *error;
        operation_failed = true;
    }
    if (heartbeat_started == false && token[0] != '\0') {
        vr_error finish_error;
        if (!source_scan_finish(database, source_uuid, token, feed_completed,
                                discovered, created_count, duplicates, pipelines,
                                scan_error[0] == '\0' ? NULL : scan_error,false,
                                NULL,NULL,NULL,&finish_error)) {
            if (error != NULL) *error = finish_error;
            goto done;
        }
    }
    if (operation_failed) {
        if (error != NULL) *error = operation_error;
        goto done;
    }
    if (error != NULL) vr_error_clear(error);
    if (!source_scan_response(discovered, duplicates, created, created_count,
                              started, started_count, json, json_length, error)) goto done;
    succeeded = true;
done:
    if (heartbeat_started) (void)source_scan_heartbeat_stop(&lease);
    for (feed_index = 0U; feed_index < created_count; ++feed_index) free(created[feed_index]);
    for (feed_index = 0U; feed_index < started_count; ++feed_index) free(started[feed_index]);
    free(created);
    free(started);
    free(pipeline_error);
    free(source_type);
    free(source_id);
    free(license);
    free(proof_url);
    free(stored_limit_text);
    free(stored_auto_text);
    vr_db_result_free(source);
    scan_feed_clear(&feed);
    if (temporary_cookie_path != NULL) (void)unlink(temporary_cookie_path);
    free(temporary_cookie_path);
    free(cookie_path);
    vr_secret_compat_free(cookies, cookies_length);
    free(proxy);
    vr_crypto_clear(token, sizeof(token));
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

#define VR_YOUTUBE_SOURCE_SCAN_WORKER_LIMIT 4U

typedef struct {
    vr_db_pool *database;
    const vr_config *config;
    char source_uuid[37];
    char token[37];
    bool has_limit;
    int64_t limit;
    bool has_auto;
    bool auto_process;
} vr_source_scan_worker_args;

static pthread_mutex_t source_scan_workers_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t source_scan_workers_condition = PTHREAD_COND_INITIALIZER;
static size_t source_scan_workers_active;

static bool source_scan_worker_reserve(vr_error *error) {
    bool reserved = false;
    (void)pthread_mutex_lock(&source_scan_workers_mutex);
    if (source_scan_workers_active < VR_YOUTUBE_SOURCE_SCAN_WORKER_LIMIT) {
        ++source_scan_workers_active;
        reserved = true;
    }
    (void)pthread_mutex_unlock(&source_scan_workers_mutex);
    if (!reserved)
        vr_error_set(error, VR_ERROR_UNAVAILABLE,
                     "YouTube source scan worker capacity reached");
    return reserved;
}

static void source_scan_worker_release(void) {
    (void)pthread_mutex_lock(&source_scan_workers_mutex);
    if (source_scan_workers_active != 0U) --source_scan_workers_active;
    (void)pthread_cond_broadcast(&source_scan_workers_condition);
    (void)pthread_mutex_unlock(&source_scan_workers_mutex);
}

void vr_youtube_sources_wait_background(void) {
    (void)pthread_mutex_lock(&source_scan_workers_mutex);
    while (source_scan_workers_active != 0U)
        (void)pthread_cond_wait(&source_scan_workers_condition,
                                &source_scan_workers_mutex);
    (void)pthread_mutex_unlock(&source_scan_workers_mutex);
}

static void *source_scan_worker(void *context) {
    vr_source_scan_worker_args *arguments = context;
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    (void)source_scan_execute(arguments->database, arguments->config,
                              arguments->source_uuid, arguments->has_limit,
                              arguments->limit, arguments->has_auto,
                              arguments->auto_process, false, 0, 0U,
                              arguments->token, &response, &response_length,
                              &error);
    free(response);
    vr_crypto_clear(arguments->token, sizeof(arguments->token));
    free(arguments);
    source_scan_worker_release();
    return NULL;
}

static void source_scan_release_claim(vr_db_pool *database,
                                      const char *source_uuid,
                                      const char *token) {
    static const char sql[] =
        "UPDATE youtube_sources SET scan_lock_owner=NULL,scan_lock_until=NULL,"
        "updated_at=now() WHERE id=$1::uuid AND scan_lock_owner=$2";
    const char *parameters[2] = {source_uuid, token};
    vr_db_result *result = NULL;
    vr_error ignored;
    (void)query(database, sql, 2, parameters, &result, &ignored);
    vr_db_result_free(result);
}

static bool source_scan_accepted_response(const char *started_at,
                                          char **json, size_t *json_length,
                                          vr_error *error) {
    vr_json_document *document = NULL;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    if (started_at == NULL ||
        !vr_json_parse("{}", 2U, 2U, &document, error) ||
        !vr_json_object_set_bool(document, "accepted", true, error) ||
        !vr_json_object_set_string(document, "scan_started_at", started_at,
                                   strlen(started_at), error) ||
        !vr_json_write(document, json, json_length, error)) goto done;
    succeeded = true;
done:
    vr_json_document_free(document);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

bool vr_youtube_sources_scan_json(vr_db_pool *database, const vr_config *config,
                                  const char *path, const char *body,
                                  size_t body_length, char **json,
                                  size_t *json_length, vr_error *error) {
    char source_uuid[37];
    vr_json_document *document = NULL;
    bool has_limit = false;
    bool has_auto = false;
    bool auto_process = true;
    int64_t limit = 20;
    const char *parameters[1];
    vr_db_result *source = NULL;
    bool succeeded;
    *json = NULL;
    *json_length = 0U;
    if (!source_uuid_from_path(path, source_uuid, error)) return false;
    if (body_length != 0U) {
        vr_json_value value;
        if (!vr_json_parse(body, body_length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                           &document, error)) return false;
        if (!vr_json_root_is_object(document)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "request body must be a JSON object");
            vr_json_document_free(document);
            return false;
        }
        if (vr_json_object_has(document, "limit")) {
            value = vr_json_object_get_value(document, vr_json_root_value(document), "limit");
            if (vr_json_object_is_null(document, "limit")) {
                has_limit = false;
            } else if (value == NULL || !vr_json_value_i64(document, value, &limit) ||
                       limit < 1 || limit > 200) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "scan_limit must be 1..200");
                vr_json_document_free(document);
                return false;
            } else {
                has_limit = true;
            }
        }
        if (vr_json_object_has(document, "auto_process")) {
            value = vr_json_object_get_value(document, vr_json_root_value(document),
                                             "auto_process");
            if (vr_json_object_is_null(document, "auto_process")) {
                has_auto = false;
            } else if (value == NULL || !vr_json_value_is_bool(document, value, &auto_process)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "auto_process must be a boolean or null");
                vr_json_document_free(document);
                return false;
            } else {
                has_auto = true;
            }
        }
    }
    parameters[0] = source_uuid;
    if (!query(database, "SELECT id FROM youtube_sources WHERE id=$1::uuid",
               1, parameters, &source, error)) {
        vr_json_document_free(document);
        return false;
    }
    if (vr_db_result_rows(source) == 0U) {
        vr_db_result_free(source);
        vr_json_document_free(document);
        vr_error_set(error, VR_ERROR_NOT_FOUND, "source not found");
        return false;
    }
    vr_db_result_free(source);
    source = NULL;
    succeeded = source_scan_execute(database, config, source_uuid, has_limit,
                                    limit, has_auto, auto_process, false, 0, 0U,
                                    NULL,
                                    json, json_length, error);
    vr_json_document_free(document);
    return succeeded;
}

bool vr_youtube_sources_scan_start_json(vr_db_pool *database,
                                        const vr_config *config,
                                        const char *path, const char *body,
                                        size_t body_length, char **json,
                                        size_t *json_length, vr_error *error) {
    char source_uuid[37];
    char token[37] = {0};
    char *started_at = NULL;
    vr_json_document *document = NULL;
    vr_db_result *source = NULL;
    vr_source_scan_worker_args *arguments = NULL;
    pthread_attr_t thread_attributes;
    pthread_t thread;
    bool has_limit = false;
    bool has_auto = false;
    bool auto_process = true;
    bool worker_reserved = false;
    bool attributes_initialized = false;
    bool launched = false;
    int64_t limit = 20;
    int thread_result;
    const char *parameters[1];
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    if (error != NULL) vr_error_clear(error);
    if (!source_uuid_from_path(path, source_uuid, error)) goto done;
    if (body_length != 0U) {
        vr_json_value value;
        if (!vr_json_parse(body, body_length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                           &document, error)) goto done;
        if (!vr_json_root_is_object(document)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "request body must be a JSON object");
            goto done;
        }
        if (vr_json_object_has(document, "limit")) {
            value = vr_json_object_get_value(document, vr_json_root_value(document), "limit");
            if (vr_json_object_is_null(document, "limit")) {
                has_limit = false;
            } else if (value == NULL || !vr_json_value_i64(document, value, &limit) ||
                       limit < 1 || limit > 200) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "scan_limit must be 1..200");
                goto done;
            } else {
                has_limit = true;
            }
        }
        if (vr_json_object_has(document, "auto_process")) {
            value = vr_json_object_get_value(document, vr_json_root_value(document),
                                             "auto_process");
            if (vr_json_object_is_null(document, "auto_process")) {
                has_auto = false;
            } else if (value == NULL || !vr_json_value_is_bool(document, value, &auto_process)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "auto_process must be a boolean or null");
                goto done;
            } else {
                has_auto = true;
            }
        }
    }
    parameters[0] = source_uuid;
    if (!query(database, "SELECT id FROM youtube_sources WHERE id=$1::uuid",
               1, parameters, &source, error)) goto done;
    if (vr_db_result_rows(source) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "source not found");
        goto done;
    }
    vr_db_result_free(source);
    source = NULL;
    if (!source_scan_claim(database, source_uuid, token, source_scan_ttl(),
                           &started_at, error)) goto done;
    if (!source_scan_worker_reserve(error)) goto done;
    worker_reserved = true;
    if (!source_scan_accepted_response(started_at, json, json_length, error)) goto done;
    arguments = calloc(1U, sizeof(*arguments));
    if (arguments == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate YouTube source scan worker");
        goto done;
    }
    arguments->database = database;
    arguments->config = config;
    (void)snprintf(arguments->source_uuid, sizeof(arguments->source_uuid), "%s", source_uuid);
    (void)snprintf(arguments->token, sizeof(arguments->token), "%s", token);
    arguments->has_limit = has_limit;
    arguments->limit = limit;
    arguments->has_auto = has_auto;
    arguments->auto_process = auto_process;
    thread_result = pthread_attr_init(&thread_attributes);
    if (thread_result != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to initialize YouTube source scan worker");
        goto done;
    }
    attributes_initialized = true;
    thread_result = pthread_attr_setdetachstate(&thread_attributes,
                                                PTHREAD_CREATE_DETACHED);
    if (thread_result == 0)
        thread_result = pthread_create(&thread, &thread_attributes,
                                       source_scan_worker, arguments);
    if (thread_result != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "unable to start YouTube source scan worker");
        goto done;
    }
    launched = true;
    worker_reserved = false;
    arguments = NULL;
    succeeded = true;
done:
    if (attributes_initialized) (void)pthread_attr_destroy(&thread_attributes);
    if (!launched && token[0] != '\0')
        source_scan_release_claim(database, source_uuid, token);
    if (!launched && worker_reserved) source_scan_worker_release();
    if (!launched) free(arguments);
    free(started_at);
    vr_db_result_free(source);
    vr_json_document_free(document);
    vr_crypto_clear(token, sizeof(token));
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

bool vr_youtube_sources_scan_identity_json(vr_db_pool *database,
                                           const vr_config *config,
                                           const char *body, size_t body_length,
                                           char **json, size_t *json_length,
                                           vr_error *error) {
    vr_json_document *document = NULL;
    vr_patch_text type = {0};
    vr_patch_text source_id = {0};
    vr_patch_text since_text = {0};
    int64_t limit = 20;
    int64_t since = 0;
    uint32_t since_nanoseconds = 0U;
    bool auto_process = true;
    bool has_since = false;
    bool has_limit = true;
    bool has_auto = true;
    char source_uuid[37];
    char *row_id = NULL;
    size_t row_id_length = 0U;
    const char *parameters[2];
    vr_db_result *result = NULL;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;
    if (!vr_json_parse(body, body_length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                       &document, error)) return false;
    if (!vr_json_root_is_object(document) ||
        !optional_text(document, "source_type", false, 0U, &type, error) ||
        !optional_text(document, "source_id", false, 0U, &source_id, error) ||
        !optional_text(document, "since", false, 0U, &since_text, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "request body must be a JSON object");
        goto done;
    }
    if (type.value == NULL || source_id.value == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "source_type and source_id are required");
        goto done;
    }
    if (vr_json_object_has(document, "limit")) {
        if (!vr_json_object_i64(document, "limit", &limit) || limit < 1 || limit > 200) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "scan_limit must be 1..200");
            goto done;
        }
    }
    if (vr_json_object_has(document, "auto_process")) {
        if (!vr_json_object_bool(document, "auto_process", &auto_process)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "auto_process must be a boolean");
            goto done;
        }
    }
    if (since_text.value != NULL) {
        has_since = scan_parse_rfc3339(since_text.value, strlen(since_text.value),
                                       &since, &since_nanoseconds);
        if (!has_since) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "since must be an RFC3339 timestamp");
            goto done;
        }
    }
    parameters[0] = type.value;
    parameters[1] = source_id.value;
    if (!query(database,
               "SELECT id::text FROM youtube_sources WHERE source_type::text=$1 AND source_id=$2",
               2, parameters, &result, error)) goto done;
    if (vr_db_result_rows(result) == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "source not found");
        goto done;
    }
    row_id = (char *)vr_db_result_value(result, 0U, 0U, &row_id_length);
    if (row_id == NULL || row_id_length != 36U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube source query returned an invalid ID");
        goto done;
    }
    memcpy(source_uuid, row_id, row_id_length);
    source_uuid[row_id_length] = '\0';
    vr_db_result_free(result);
    result = NULL;
    succeeded = source_scan_execute(database, config, source_uuid, has_limit,
                                    limit, has_auto, auto_process, has_since, since,
                                    since_nanoseconds,
                                    NULL,
                                    json, json_length, error);
done:
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(type.owned);
    free(source_id.owned);
    free(since_text.owned);
    return succeeded;
}

bool vr_youtube_ingest_json(vr_db_pool *database, const char *body,
                            size_t body_length, bool *deduped,
                            char **json, size_t *json_length,
                            vr_error *error) {
    vr_json_document *document = NULL;
    vr_json_document *response = NULL;
    const char *url = NULL;
    const char *license = "authorized";
    const char *proof_text = NULL;
    size_t url_length = 0U;
    size_t license_length = 0U;
    size_t proof_length = 0U;
    vr_json_value value;
    char video_id[12];
    char task_uuid[37];
    char *proof = NULL;
    bool has_auto_publish = false;
    bool auto_publish;
    bool owned = false;
    bool succeeded = false;
    const char *parameters[2];
    vr_db_result *result = NULL;
    *deduped = false;
    *json = NULL;
    *json_length = 0U;
    if (error != NULL) vr_error_clear(error);
    if (!vr_json_parse(body, body_length, VR_YOUTUBE_SOURCES_JSON_LIMIT,
                       &document, error)) goto done;
    if (!vr_json_root_is_object(document)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "request body must be a JSON object");
        goto done;
    }
    if (!vr_json_object_string(document, "url", &url, &url_length) ||
        memchr(url, '\0', url_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "url must be a string");
        goto done;
    }
    if (vr_json_object_has(document, "license")) {
        if (!vr_json_object_string(document, "license", &license, &license_length) ||
            memchr(license, '\0', license_length) != NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "license must be a string");
            goto done;
        }
    } else {
        license_length = strlen(license);
    }
    if (vr_json_object_has(document, "proof_url") &&
        !vr_json_object_is_null(document, "proof_url")) {
        value = vr_json_object_get_value(document, vr_json_root_value(document),
                                         "proof_url");
        if (value == NULL ||
            !vr_json_value_is_string(document, value, &proof_text, &proof_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "proof_url must be a string or null");
            goto done;
        }
    }
    if (vr_json_object_has(document, "auto_publish") &&
        !vr_json_object_is_null(document, "auto_publish")) {
        value = vr_json_object_get_value(document, vr_json_root_value(document),
                                         "auto_publish");
        if (value == NULL ||
            !vr_json_value_is_bool(document, value, &auto_publish)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "auto_publish must be a boolean or null");
            goto done;
        }
        has_auto_publish = true;
    }
    (void)has_auto_publish;
    (void)auto_publish;
    if (!((license_length == 3U && memcmp(license, "own", 3U) == 0) ||
          (license_length == 10U && memcmp(license, "authorized", 10U) == 0) ||
          (license_length == 2U && memcmp(license, "cc", 2U) == 0) ||
          (license_length == 7U && memcmp(license, "unknown", 7U) == 0))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube license");
        goto done;
    }
    if (proof_text != NULL &&
        !verify_ingest_proof(proof_text, proof_length, &proof, error)) goto done;
    if (!vr_youtube_video_id_from_url(url, video_id, error)) goto done;
    if (!vr_youtube_ingest_create_task(database, video_id, license, 0,
                                       task_uuid, deduped, error)) goto done;
    if (*deduped) {
        vr_error ownership_error;
        if (!youtube_ingest_owned(database, task_uuid, &owned, &ownership_error) ||
            !owned) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "YouTube video was imported by the original V1 service");
            goto done;
        }
    } else if (proof != NULL) {
        static const char proof_sql[] =
            "UPDATE tasks SET source_proof_url=$1 WHERE id=$2::uuid";
        parameters[0] = proof;
        parameters[1] = task_uuid;
        if (!query(database, proof_sql, 2, parameters, &result, error)) goto done;
        vr_db_result_free(result);
        result = NULL;
    }
    if (!vr_json_parse("{}", 2U, 2U, &response, error) ||
        !vr_json_object_set_string(response, "task_id", task_uuid,
                                   strlen(task_uuid), error) ||
        !vr_json_object_set_bool(response, "deduped", *deduped, error) ||
        !vr_json_object_set_string(response, "source_id", video_id,
                                   strlen(video_id), error) ||
        !vr_json_write(response, json, json_length, error)) goto done;
    succeeded = true;
done:
    vr_db_result_free(result);
    vr_json_document_free(response);
    vr_json_document_free(document);
    free(proof);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

/* Rust SourceRead uses Chrono DateTime<Utc> serde (Z, 0/3/6 fractional
 * digits for PostgreSQL microseconds). Format only the list DTO's typed
 * date fields; retain source_fields_sql for create/patch receipts and
 * order by the original timestamptz rather than serialized text. */
#define VR_SOURCE_READ_US(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define VR_SOURCE_READ_UTC(expr) \
    "(to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " VR_SOURCE_READ_US(expr) "='000000' THEN ''" \
    " WHEN right(" VR_SOURCE_READ_US(expr) ",3)='000' THEN '.'||left(" \
    VR_SOURCE_READ_US(expr) ",3) ELSE '.'||" VR_SOURCE_READ_US(expr) " END ||'Z')"

bool vr_youtube_sources_list_json(vr_db_pool *database, char **json,
                                  size_t *json_length, vr_error *error) {
    static const char sql[] =
        "SELECT COALESCE(jsonb_agg(to_jsonb(source_row)||jsonb_build_object("
        "'created_at'," VR_SOURCE_READ_UTC("source_row.created_at") ","
        "'updated_at'," VR_SOURCE_READ_UTC("source_row.updated_at") ","
        "'last_scan_started_at'," VR_SOURCE_READ_UTC("source_row.last_scan_started_at") ","
        "'last_scan_finished_at'," VR_SOURCE_READ_UTC("source_row.last_scan_finished_at") ","
        "'last_nonempty_scan_finished_at'," VR_SOURCE_READ_UTC("source_row.last_nonempty_scan_finished_at")
        ") ORDER BY source_row.created_at DESC)::text,'[]') FROM (";
    static const char tail[] = ") source_row";
    const size_t source_length = sizeof(source_fields_sql) - 1U;
    const size_t sql_length = sizeof(sql) - 1U;
    const size_t tail_length = sizeof(tail) - 1U;
    char *statement;
    vr_db_result *result = NULL;
    bool succeeded;
    *json = NULL;
    *json_length = 0U;
    if (source_length > SIZE_MAX - sql_length - tail_length - 1U) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube source query is too large");
        return false;
    }
    statement = malloc(sql_length + source_length + tail_length + 1U);
    if (statement == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube source query");
        return false;
    }
    memcpy(statement, sql, sql_length);
    memcpy(statement + sql_length, source_fields_sql, source_length);
    memcpy(statement + sql_length + source_length, tail, tail_length + 1U);
    succeeded = query(database, statement, 0, NULL, &result, error) &&
                copy_json_column(result, json, json_length, error);
    free(statement);
    vr_db_result_free(result);
    return succeeded;
}

/* The original Path<Uuid> accepts simple and hyphenated hexadecimal
 * spellings. Restrict this improvement to a single hex segment with no
 * additional URI syntax; raw alias, braced and URN spelling remain held.
 * Do not broaden the separate scan/admission parser. */
static bool source_mutation_id(const char *path,char id[37]) {
    static const char api[]="/api/v1";
    static const char prefix[]="/youtube/sources/";
    if(!path)return false;
    const char *local=!strncmp(path,api,sizeof(api)-1U)?path+sizeof(api)-1U:path;
    if(strncmp(local,prefix,sizeof(prefix)-1U))return false;
    const char *part=local+sizeof(prefix)-1U;
    size_t length=strlen(part);
    return (length==32U||length==36U)&&vr_subtitle_uuid(part,length,id);
}
bool vr_youtube_sources_mutation_path_valid(const char *path) {
    char id[37];return source_mutation_id(path,id);
}

/* Declaration order of the original Rust SourcePatch is also its serde
 * sequence order. Map and full positional forms share typed field extraction;
 * never reserialize user JSON or relax duplicate known-key rejection. */
typedef enum {
    SOURCE_PATCH_LICENSE, SOURCE_PATCH_PROOF, SOURCE_PATCH_ENABLED,
    SOURCE_PATCH_INTERVAL, SOURCE_PATCH_LIMIT, SOURCE_PATCH_AUTO,
    SOURCE_PATCH_DISPLAY, SOURCE_PATCH_FIELD_COUNT
} source_patch_field;
static const char *const source_patch_names[SOURCE_PATCH_FIELD_COUNT]={
    "license","proof_url","enabled","scan_interval_minutes",
    "scan_limit","auto_process","display_name"
};
static bool source_patch_shape(const vr_json_document *doc,
                               vr_json_value fields[SOURCE_PATCH_FIELD_COUNT]) {
    vr_json_value root=vr_json_root_value(doc);
    const bool object=vr_json_root_is_object(doc);
    if (!object && (!vr_json_value_is_array(doc,root) ||
                    vr_json_value_size(doc,root)!=SOURCE_PATCH_FIELD_COUNT)) return false;
    for (size_t i=0U;i<SOURCE_PATCH_FIELD_COUNT;++i) {
        if (object && vr_json_object_key_count(doc,source_patch_names[i])>1U) return false;
        vr_json_value value=object?vr_json_object_get_value(doc,root,source_patch_names[i]):
                                   vr_json_array_get_value(doc,root,i);
        fields[i]=value;
        if (!value || vr_json_value_is_null(doc,value)) continue;
        if (i==SOURCE_PATCH_ENABLED || i==SOURCE_PATCH_AUTO) {
            bool parsed=false;
            if (!vr_json_value_is_bool(doc,value,&parsed)) return false;
        } else if (i==SOURCE_PATCH_INTERVAL || i==SOURCE_PATCH_LIMIT) {
            int64_t parsed=0;
            if (!vr_json_value_i64(doc,value,&parsed) || parsed<INT32_MIN || parsed>INT32_MAX) return false;
        } else {
            const char *text=NULL;size_t n=0U;
            if (!vr_json_value_is_string(doc,value,&text,&n)) return false;
        }
    }
    return true;
}

static bool source_patch_depth_ok(const char *body,size_t length) {
    size_t depth=0U;bool quoted=false,escape=false;
    for (size_t i=0U;i<length;++i) {
        const char c=body[i];
        if (quoted) {
            if (escape) escape=false;
            else if (c=='\\') escape=true;
            else if (c=='"') quoted=false;
        } else if (c=='"') quoted=true;
        else if (c=='{' || c=='[') {if (++depth>127U) return false;}
        else if (c=='}' || c==']') {if (!depth) return false;--depth;}
    }
    return !quoted && !depth;
}

/* Postcommit SourceRead projection uses the same five UTC fields as list.
 * Other create/scan receipt callers deliberately keep their existing loader. */
static bool source_patch_read_json(vr_db_pool *database,const char *id,const atomic_bool *cancel,
                                   char **json,size_t *length,vr_error *error) {
    static const char front[]=
        "SELECT CASE WHEN source_row.created_at IS NULL OR source_row.updated_at IS NULL"
        " OR source_row.scan_running IS NULL OR NOT isfinite(source_row.created_at) OR NOT isfinite(source_row.updated_at)"
        " OR COALESCE(NOT isfinite(source_row.last_scan_started_at),false)"
        " OR COALESCE(NOT isfinite(source_row.last_scan_finished_at),false)"
        " OR COALESCE(NOT isfinite(source_row.last_nonempty_scan_finished_at),false)"
        " THEN NULL ELSE (to_jsonb(source_row)||jsonb_build_object("
        "'created_at'," VR_SOURCE_READ_UTC("source_row.created_at") ","
        "'updated_at'," VR_SOURCE_READ_UTC("source_row.updated_at") ","
        "'last_scan_started_at'," VR_SOURCE_READ_UTC("source_row.last_scan_started_at") ","
        "'last_scan_finished_at'," VR_SOURCE_READ_UTC("source_row.last_scan_finished_at") ","
        "'last_nonempty_scan_finished_at'," VR_SOURCE_READ_UTC("source_row.last_nonempty_scan_finished_at")
        "))::text END FROM (";
    static const char tail[]=" WHERE id=$1::uuid) source_row";
    char statement[sizeof(front)+sizeof(source_fields_sql)+sizeof(tail)];
    int n=snprintf(statement,sizeof(statement),"%s%s%s",front,source_fields_sql,tail);
    vr_db_result *row=NULL;vr_db_transaction *tx=NULL;bool okay=false;
    if (n<0 || (size_t)n>=sizeof(statement)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to serialize YouTube source receipt");return false;
    }
    if(cancel){
        if(atomic_load(cancel)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"source read interrupted");return false;}
        if(!vr_db_transaction_begin(database,&tx,error)||
           !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&row,error))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&row,error))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,&row,error))goto done;
        vr_db_result_free(row);row=NULL;
        if(atomic_load(cancel)){vr_error_set(error,VR_ERROR_UNAVAILABLE,"source read interrupted");goto done;}
        if(!vr_db_transaction_query(tx,statement,1,(const char *const[]){id},&row,error))goto done;
    }else if(!query(database,statement,1,(const char *const[]){id},&row,error))goto done;
    if (!vr_db_result_rows(row)) vr_error_set(error,VR_ERROR_NOT_FOUND,"source not found");
    else if (vr_db_result_is_null(row,0U,0U))
        vr_error_set(error,VR_ERROR_INTERNAL,"source receipt cannot decode as Chrono UTC");
    else okay=copy_json_column(row,json,length,error);
done:
    vr_db_result_free(row);
    if(tx&&!vr_db_transaction_rollback_checked(tx)&&okay){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"source read release uncertain");okay=false;
    }
    if(cancel&&atomic_load(cancel)){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"source read interrupted");okay=false;
    }
    if(!okay){free(*json);*json=NULL;*length=0U;}
    return okay;
}

#undef VR_SOURCE_READ_UTC
#undef VR_SOURCE_READ_US

bool vr_youtube_sources_get_json(vr_db_pool *database,const char *path,const atomic_bool *cancel,
                                 char **json,size_t *length,vr_error *error){
    if(!json||!length){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid YouTube source output");return false;}
    *json=NULL;*length=0U;
    char id[37];
    if(!source_mutation_id(path,id)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Invalid URL: invalid YouTube source ID");return false;
    }
    /* Both Rust get_one and PATCH call the same load() projection. */
    if(!cancel){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"source read cancellation owner required");return false;}
    return source_patch_read_json(database,id,cancel,json,length,error);
}

bool vr_youtube_sources_patch_json(vr_db_pool *database, const char *path,
                                   const char *body, size_t body_length,
                                   char **json, size_t *json_length,
                                   unsigned int *rejection_status,bool *plain_error,
                                   vr_error *error) {
    static const char update_sql[] =
        "UPDATE youtube_sources SET license=COALESCE($1::youtube_source_license,license),"
        "proof_url=CASE WHEN $2::boolean THEN $3::text ELSE proof_url END,"
        "enabled=COALESCE($4::boolean,enabled),"
        "scan_interval_minutes=COALESCE($5::integer,scan_interval_minutes),"
        "scan_limit=COALESCE($6::integer,scan_limit),"
        "auto_process=COALESCE($7::boolean,auto_process),"
        "display_name=CASE WHEN $8::boolean THEN $9::text ELSE display_name END,"
        "updated_at=now() WHERE id=$10::uuid";
    char id[37];
    char interval_storage[32];
    char limit_storage[32];
    char enabled_storage[6];
    char auto_storage[6];
    char proof_set_storage[6];
    char display_set_storage[6];
    const char *license_parameter = NULL;
    const char *interval_parameter = NULL;
    const char *limit_parameter = NULL;
    const char *enabled_parameter = NULL;
    const char *auto_parameter = NULL;
    const char *proof_set_parameter;
    const char *display_set_parameter;
    const char *parameters[10];
    vr_patch_text license = {0};
    vr_patch_text proof = {0};
    vr_patch_text display = {0};
    vr_json_document *document = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    unsigned long affected_rows = 0UL;
    bool succeeded = false;
    *json = NULL;
    *json_length = 0U;*rejection_status=500U;*plain_error=false;
    vr_error_clear(error);
    if (!source_mutation_id(path,id)) {
        *rejection_status=400U;*plain_error=true;
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Invalid URL: invalid YouTube source ID");return false;
    }
    if (body_length>VR_YOUTUBE_SOURCES_JSON_LIMIT) {
        *rejection_status=413U;*plain_error=true;
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Failed to buffer the request body: length limit exceeded");return false;
    }
    if (!body || !source_patch_depth_ok(body,body_length) ||
        !vr_json_parse(body,body_length,VR_YOUTUBE_SOURCES_JSON_LIMIT,&document,error)) {
        *rejection_status=400U;*plain_error=true;
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Failed to parse the request body as JSON");goto done;
    }
    vr_json_value fields[SOURCE_PATCH_FIELD_COUNT];
    if (!source_patch_shape(document,fields)) {
        *rejection_status=422U;*plain_error=true;
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Failed to deserialize the JSON body into the target type");goto done;
    }
    /* Typed serde extraction completes first, then original business
     * interval, limit and license validation order. */
    if (!optional_integer(document,fields[SOURCE_PATCH_INTERVAL],"scan_interval_minutes",1,1440,
                          interval_storage,&interval_parameter,error) ||
        !optional_integer(document,fields[SOURCE_PATCH_LIMIT],"scan_limit",1,200,
                          limit_storage,&limit_parameter,error)) goto done;
    if (!optional_text_value(document,fields[SOURCE_PATCH_LICENSE],"license",false,0U,&license,error)) goto done;
    if (license.value != NULL) {
        if (!valid_license(license.value)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported source license");
            goto done;
        }
        license_parameter = license.value;
    }
    if (!optional_text_value(document,fields[SOURCE_PATCH_PROOF],"proof_url",true,SIZE_MAX,&proof,error) ||
        !optional_text_value(document,fields[SOURCE_PATCH_DISPLAY],"display_name",true,255U,&display,error) ||
        !optional_boolean(document,fields[SOURCE_PATCH_ENABLED],"enabled",enabled_storage,&enabled_parameter,error) ||
        !optional_boolean(document,fields[SOURCE_PATCH_AUTO],"auto_process",auto_storage,&auto_parameter,error)) goto done;
    /* Serde's Option<Option<String>> without a custom deserializer maps
     * literal null to outer None; whitespace strings are Some(Some(...))
     * and normalize to SQL NULL, i.e. an explicit clear. */
    if (vr_json_value_is_null(document,fields[SOURCE_PATCH_PROOF])) proof.present=false;
    if (vr_json_value_is_null(document,fields[SOURCE_PATCH_DISPLAY])) display.present=false;
    (void)snprintf(proof_set_storage, sizeof(proof_set_storage), "%s",
                   proof.present ? "true" : "false");
    (void)snprintf(display_set_storage, sizeof(display_set_storage), "%s",
                   display.present ? "true" : "false");
    proof_set_parameter = proof_set_storage;
    display_set_parameter = display_set_storage;
    parameters[0] = license_parameter;
    parameters[1] = proof_set_parameter;
    parameters[2] = proof.value;
    parameters[3] = enabled_parameter;
    parameters[4] = interval_parameter;
    parameters[5] = limit_parameter;
    parameters[6] = auto_parameter;
    parameters[7] = display_set_parameter;
    parameters[8] = display.value;
    parameters[9] = id;
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, update_sql, 10, parameters,
                                 &result, error)) goto done;
    if (!vr_db_result_affected_rows(result, &affected_rows)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "database did not return affected row count");
        goto done;
    }
    vr_db_result_free(result);
    result = NULL;
    if (affected_rows == 0UL) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "source not found");
        goto done;
    }
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        goto done;
    }
    transaction = NULL;
    succeeded = source_patch_read_json(database,id,NULL,json,json_length,error);
done:
    if (!succeeded && !*plain_error)
        *rejection_status=error->code==VR_ERROR_INVALID_ARGUMENT?400U:
                          error->code==VR_ERROR_NOT_FOUND?404U:500U;
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(license.owned);
    free(proof.owned);
    free(display.owned);
    return succeeded;
}

bool vr_youtube_sources_delete_json(vr_db_pool *database, const char *path,
                                    char **json, size_t *json_length,
                                    vr_error *error) {
    static const char sql[] = "DELETE FROM youtube_sources WHERE id=$1::uuid";
    char id[37];
    const char *parameters[1];
    vr_db_result *result = NULL;
    unsigned long affected_rows = 0UL;
    *json = NULL;
    *json_length = 0U;
    if (!source_mutation_id(path,id)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Invalid URL: invalid YouTube source ID");return false;
    }
    /* Provision the fixed receipt before the auto-committed DELETE; avoid
     * introducing a post-effect allocation failure in the service layer. */
    char *receipt=strdup("{\"ok\":true}");
    if(!receipt){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to allocate YouTube source response");return false;}
    parameters[0] = id;
    if (!query(database, sql, 1, parameters, &result, error)){free(receipt);return false;}
    if (!vr_db_result_affected_rows(result, &affected_rows)) {
        vr_db_result_free(result);free(receipt);
        vr_error_set(error, VR_ERROR_INTERNAL, "database did not return affected row count");
        return false;
    }
    vr_db_result_free(result);
    if (affected_rows == 0UL) {
        free(receipt);vr_error_set(error, VR_ERROR_NOT_FOUND, "source not found");
        return false;
    }
    if(affected_rows!=1UL){free(receipt);vr_error_set(error,VR_ERROR_INTERNAL,"unexpected YouTube source delete row count");return false;}
    *json=receipt;*json_length=strlen(receipt);
    return true;
}

/* B130 shared continuation; draft entry points remain fixture-only. */
struct vr_subscription_worker {
    vr_db_pool *database;
    const atomic_bool *stop;
    bool default_direct;
    char *user_agent;
    char *flat_binary;
    char flat_timeout[4];
};
struct vr_youtube_subscription_due {
    vr_db_pool *database;
    const vr_subscription_worker *worker;
    vr_intake_heartbeat intake;
    subscription_direct_guard direct_scope; /* stop!=NULL marks a scoped claim */
    const vr_v2_manual_scan_owner *manual_owner;const atomic_bool *manual_cancel;
    char uuid[37],token[37],type[9],id[129],license[16];
    char *proof;
    int64_t ttl;
    size_t limit,input_count;
    bool auto_process,any_flat_success,consumed,worker_held,rss_started;
    vr_youtube_subscription_phase phase;
    vr_scan_feed feed;
    const char *failure;
};
static bool subscription_enabled(void){
#if defined(VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY == 1
    return true;
#else
    return false;
#endif
}
static bool subscription_gate(const vr_youtube_subscription_gate *g){
    return subscription_enabled()&&g&&g->owned_database_validated&&g->isolated_synthetic_feed;
}
static bool worker_active(const vr_subscription_worker *w){return w&&subscription_active(w->stop);}
static bool worker_claim(const vr_subscription_worker *w,const vr_youtube_subscription_due *d){
    return worker_active(w)&&d&&d->worker==w&&d->database==w->database&&!d->consumed&&!d->worker_held;
}
static bool subscription_uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    unsigned char bytes[16];return vr_agent_uuid_parse(s,36U,bytes);
}
static bool subscription_error(vr_error *e,vr_error_code code,const char *detail){
    vr_error_set(e,code,"%s",detail);return false;
}
void vr_youtube_subscription_ids_clear(vr_youtube_subscription_ids *ids){
    if(ids){free(ids->ids);*ids=(vr_youtube_subscription_ids){0};}
}
static vr_youtube_subscription_result subscription_list(vr_db_pool *db,
    const atomic_bool *cancel,vr_youtube_subscription_ids *out,bool check_pause,vr_error *e){
    if(!out||out->ids||out->count||!e||!subscription_active(cancel))return VR_SUB_DUE_HELD;
    vr_error_clear(e);
    if(!db)return VR_SUB_DUE_ERROR;
    if(check_pause){
        bool paused=false;if(!vr_download_queue_paused(db,&paused,e))return VR_SUB_DUE_ERROR;
        if(paused)return VR_SUB_DUE_SKIPPED;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_youtube_subscription_result status=VR_SUB_DUE_ERROR;
    char (*ids)[37]=NULL;
    if(!vr_db_transaction_begin(db,&tx,e)||!subscription_timeout(tx,e)||!source_tx_query(tx,
        "SELECT id::text FROM youtube_sources WHERE enabled=true"
        " AND (COALESCE(last_scan_finished_at,last_scan_started_at) IS NULL"
        " OR COALESCE(last_scan_finished_at,last_scan_started_at)+scan_interval_minutes*interval '1 minute'<=now())"
        " AND (scan_lock_until IS NULL OR scan_lock_until<now())"
        " ORDER BY COALESCE(last_scan_finished_at,last_scan_started_at,created_at),id LIMIT 4097",0,NULL,&r,e))goto done;
    size_t n=vr_db_result_rows(r);
    if(n>4096U){status=VR_SUB_DUE_HELD;goto done;} /* never silent prefix */
    if(!n){status=VR_SUB_DUE_SKIPPED;goto done;}
    ids=calloc(n,sizeof(*ids));if(!ids)goto done;
    for(size_t i=0;i<n;i++){
        const char *id=vr_db_result_value(r,i,0U,NULL);
        if(!subscription_active(cancel)||!subscription_uuid(id)){status=VR_SUB_DUE_HELD;goto done;}
        memcpy(ids[i],id,37U);
    }
    if(!subscription_active(cancel)){status=VR_SUB_DUE_HELD;goto done;}
    out->ids=ids;out->count=n;ids=NULL;status=VR_SUB_DUE_READY;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);free(ids);
    if(status==VR_SUB_DUE_HELD)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube due source list outside qualified bounds");
    else if(status==VR_SUB_DUE_ERROR&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"YouTube due source list failed");
    return status;
}
vr_youtube_subscription_result vr_youtube_subscription_due_list(vr_db_pool *db,
    const vr_youtube_subscription_gate *gate,const atomic_bool *cancel,vr_youtube_subscription_ids *out,vr_error *e){
    return subscription_gate(gate)?subscription_list(db,cancel,out,true,e):VR_SUB_DUE_HELD;
}
vr_youtube_subscription_result vr_subscription_worker_list(const vr_subscription_worker *w,
    vr_youtube_subscription_ids *out,vr_error *e){
    return worker_active(w)?subscription_list(w->database,w->stop,out,true,e):VR_SUB_DUE_HELD;
}
static bool subscription_license(const char *s){
    return s&&(!strcmp(s,"own")||!strcmp(s,"authorized")||!strcmp(s,"cc")||!strcmp(s,"unknown"));
}
static bool subscription_url(const char *s,vr_error *e){
    if(!s)return true; /* Original canonical URL derived from source identity. */
    size_t n=strlen(s);if(!n||n>4096U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];if(c<=0x20U||c>=0x7fU||c=='\\')return false;
    }
    CURLU *url=NULL;
    bool ok=source_url_parse(&url,s,true,e)&&url;
    if(url)curl_url_cleanup(url);
    return ok; /* URL parser only, never curl_easy or dial */
}
static vr_youtube_subscription_result subscription_claim(vr_db_pool *db,
    const vr_subscription_worker *w,const char *source_uuid,int64_t configured_ttl,
    const atomic_bool *cancel,vr_youtube_subscription_due **out,
    vr_subscription_scope_result *direct,bool flat,vr_error *e){
    if(!out||*out||!e||!subscription_active(cancel)||!subscription_uuid(source_uuid))return VR_SUB_DUE_HELD;
    vr_error_clear(e);if(!db)return VR_SUB_DUE_ERROR;
    if(!direct){
        bool paused=false;if(!vr_download_queue_paused(db,&paused,e))return VR_SUB_DUE_ERROR;
        if(paused)return VR_SUB_DUE_SKIPPED;
    }
    /* Rust lower-bounds TTL at60 without upper bound. Hold exceptional long
     * values instead of enabling a long-lived synthetic claim. */
    int64_t ttl=configured_ttl<60?60:configured_ttl;
    if(ttl>3600){vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube due scan TTL outside qualified bounds");return VR_SUB_DUE_HELD;}
    vr_youtube_subscription_due *d=calloc(1,sizeof(*d));if(!d)return VR_SUB_DUE_ERROR;
    d->database=db;d->worker=w;d->ttl=ttl;d->phase=VR_SUB_PRIMARY;memcpy(d->uuid,source_uuid,37U);
    if(direct)d->direct_scope=(subscription_direct_guard){.stop=w->stop,.default_direct=w->default_direct,
        .flat=flat?w:NULL};
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_youtube_subscription_result status=VR_SUB_DUE_ERROR;
    char ttl_text[16];(void)snprintf(ttl_text,sizeof(ttl_text),"%lld",(long long)ttl);
    if (w && !vr_intake_heartbeat_start(&d->intake, ttl)) { status=VR_SUB_DUE_HELD; goto done; }
    if(!make_uuid(d->token,e)||!vr_db_transaction_begin(db,&tx,e)||
       !subscription_write_setup(tx,direct?&d->direct_scope:NULL,e))goto done;
    if(direct){
        vr_subscription_scope_result scope=subscription_scope_read(tx,&d->direct_scope,true,true,
            &d->direct_scope.compatibility,e);
        if(scope!=VR_SUB_SCOPE_READY){
            *direct=scope;
            status=scope==VR_SUB_SCOPE_HELD?VR_SUB_DUE_HELD:
                scope==VR_SUB_SCOPE_ERROR?VR_SUB_DUE_ERROR:VR_SUB_DUE_SKIPPED;
            goto done;
        }
    }
    if(!source_tx_query(tx,"UPDATE youtube_sources SET scan_lock_owner=$1,scan_lock_until=now()+($3::bigint*interval '1 second'),"
        "last_scan_started_at=now(),last_scan_error=NULL,updated_at=now() WHERE id=$2::uuid"
        " AND (scan_lock_until IS NULL OR scan_lock_until<now()) AND enabled=true"
        " AND (COALESCE(last_scan_finished_at,last_scan_started_at) IS NULL"
        " OR COALESCE(last_scan_finished_at,last_scan_started_at)+scan_interval_minutes*interval '1 minute'<=now())"
        " RETURNING source_type::text,CASE WHEN octet_length(source_id)<=128 THEN source_id END,"
        "license::text,CASE WHEN octet_length(proof_url)<=2048 THEN proof_url END,scan_limit::text,auto_process,"
        "CASE WHEN octet_length(source_url)<=4096 THEN source_url END,"
        "COALESCE(octet_length(proof_url)>2048,false) OR COALESCE(octet_length(source_url)>4096,false)",3,
        (const char *const[]){d->token,d->uuid,ttl_text},&r,e))goto done;
    if(!vr_db_result_rows(r)){status=VR_SUB_DUE_SKIPPED;goto done;}
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *type=vr_db_result_value(r,0U,0U,NULL),*id=vr_db_result_value(r,0U,1U,NULL),
        *license=vr_db_result_value(r,0U,2U,NULL),*limit=vr_db_result_value(r,0U,4U,NULL),
        *automatic=vr_db_result_value(r,0U,5U,NULL),*url=vr_db_result_value(r,0U,6U,NULL),
        *over=vr_db_result_value(r,0U,7U,NULL);
    if(!type||!id||!source_scan_id_valid(type,id,strlen(id))||!subscription_license(license)||
       !limit||!automatic||(strcmp(automatic,"t")&&strcmp(automatic,"f"))||!over||strcmp(over,"f")||
       !subscription_url(url,e)){status=VR_SUB_DUE_HELD;goto done;}
    errno=0;char *end=NULL;long parsed=strtol(limit,&end,10);
    if(errno||!end||*end||end==limit){status=VR_SUB_DUE_HELD;goto done;}
    if(parsed<1)parsed=1;
    if(parsed>200)parsed=200;
    d->limit=(size_t)parsed;d->auto_process=!strcmp(automatic,"t");
    (void)snprintf(d->type,sizeof(d->type),"%s",type);(void)snprintf(d->id,sizeof(d->id),"%s",id);
    (void)snprintf(d->license,sizeof(d->license),"%s",license);
    if(!copy_result_text(r,0U,3U,&d->proof,e))goto done;
    if(!subscription_active(cancel)){status=VR_SUB_DUE_HELD;goto done;}
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;if(direct)status=VR_SUB_DUE_HELD;goto done;}
    tx=NULL;*out=d;d=NULL;status=VR_SUB_DUE_READY;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);vr_youtube_subscription_free(d);
    if(status==VR_SUB_DUE_HELD&&!direct)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube due source snapshot outside qualified bounds");
    else if(status==VR_SUB_DUE_HELD&&e->code==VR_ERROR_NONE)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube due source claim held");
    else if(status==VR_SUB_DUE_ERROR&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_INTERNAL,"YouTube due source claim failed");
    return status;
}
vr_youtube_subscription_result vr_youtube_subscription_due_claim(vr_db_pool *db,
    const vr_youtube_subscription_gate *gate,const char *source_uuid,int64_t ttl,
    const atomic_bool *cancel,vr_youtube_subscription_due **out,vr_error *e){
    return subscription_gate(gate)?subscription_claim(db,NULL,source_uuid,ttl,cancel,out,NULL,false,e):VR_SUB_DUE_HELD;
}
vr_youtube_subscription_result vr_subscription_worker_claim(const vr_subscription_worker *w,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **out,vr_error *e){
    return worker_active(w)?subscription_claim(w->database,w,uuid,ttl,w->stop,out,NULL,false,e):VR_SUB_DUE_HELD;
}
static vr_subscription_scope_result subscription_scope_result(vr_youtube_subscription_result result){
    switch(result){
    case VR_SUB_DUE_READY:return VR_SUB_SCOPE_READY;
    case VR_SUB_DUE_SKIPPED:return VR_SUB_SCOPE_SKIPPED;
    case VR_SUB_DUE_ERROR:return VR_SUB_SCOPE_ERROR;
    default:return VR_SUB_SCOPE_HELD;
    }
}
static vr_subscription_scope_result worker_claim_direct(const vr_subscription_worker *w,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **out,bool flat,vr_error *e){
    if(!e||!worker_active(w))return VR_SUB_SCOPE_HELD;
    vr_subscription_scope_result scope=VR_SUB_SCOPE_READY;
    vr_youtube_subscription_result result=subscription_claim(w->database,w,uuid,ttl,w->stop,out,&scope,flat,e);
    return scope==VR_SUB_SCOPE_READY?subscription_scope_result(result):scope;
}
vr_subscription_scope_result vr_subscription_worker_claim_direct(const vr_subscription_worker *w,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **out,vr_error *e){
    return worker_claim_direct(w,uuid,ttl,out,false,e);
}
vr_subscription_scope_result vr_subscription_worker_claim_direct_flat(const vr_subscription_worker *w,
    const char *uuid,int64_t ttl,vr_youtube_subscription_due **out,vr_error *e){
    return worker_claim_direct(w,uuid,ttl,out,true,e);
}
/* B240 force claim reuses this private continuation only. */
#include "v2_youtube_manual_scan_draft.inc"
static bool subscription_view(const vr_youtube_subscription_due *d,vr_youtube_subscription_intent *view){
    if(!view)return false;
    *view=(vr_youtube_subscription_intent){0};
    if(!d)return false;
    view->phase=d->phase;view->scan_limit=d->limit;view->auto_process=d->auto_process;
    memcpy(view->canonical_type,d->type,sizeof(d->type));memcpy(view->canonical_id,d->id,sizeof(d->id));
    if(d->phase==VR_SUB_PRIMARY){
        (void)snprintf(view->derived_url,sizeof(view->derived_url),!strcmp(d->type,"channel")?
            "https://www.youtube.com/channel/%s/videos":"https://www.youtube.com/playlist?list=%s",d->id);
    }else if(d->phase==VR_SUB_SHORTS){
        (void)snprintf(view->derived_url,sizeof(view->derived_url),"https://www.youtube.com/channel/%s/shorts",d->id);
    }else if(d->phase==VR_SUB_RSS){
        (void)snprintf(view->derived_url,sizeof(view->derived_url),"https://www.youtube.com/feeds/videos.xml?%s=%s",
            !strcmp(d->type,"channel")?"channel_id":"playlist_id",d->id);
    }
    return true; /* textual intent only, not actual transport permission */
}
bool vr_youtube_subscription_view(const vr_youtube_subscription_due *d,vr_youtube_subscription_intent *view){
    return subscription_view(subscription_enabled()&&d&&!d->worker&&!d->consumed&&
        manual_scan_continuation(d,d->manual_cancel)?d:NULL,view);
}
bool vr_subscription_worker_view(const vr_subscription_worker *w,const vr_youtube_subscription_due *d,
    vr_youtube_subscription_intent *view){
    return subscription_view(worker_claim(w,d)?d:NULL,view);
}
static bool subscription_owns(vr_youtube_subscription_due *d,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(vr_db_transaction_begin(d->database,&tx,e)&&subscription_timeout(tx,e)&&source_tx_query(tx,
        "SELECT id FROM youtube_sources WHERE id=$1::uuid AND scan_lock_owner=$2"
        " AND isfinite(scan_lock_until) AND scan_lock_until>clock_timestamp()"
        " AND ($3::text IS NULL OR (enabled AND source_type::text=$3 AND source_id=$4))",4,
        (const char *const[]){d->uuid,d->token,d->worker?d->type:NULL,d->worker?d->id:NULL},&r,e)){
        ok=vr_db_result_rows(r)==1U;
        if(!ok)vr_error_set(e,VR_ERROR_CONFLICT,"YouTube source scan lease lost");
    }
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool subscription_renew(vr_youtube_subscription_due *d,const atomic_bool *cancel,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;unsigned long rows=0;
    char ttl[16];(void)snprintf(ttl,sizeof(ttl),"%lld",(long long)d->ttl);
    const subscription_direct_guard *guard=d->direct_scope.stop?&d->direct_scope:NULL;
    if (d->worker && !vr_intake_heartbeat_start(&d->intake, d->ttl)) {
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube subscription clock unavailable");
        return false;
    }
    if(!vr_db_transaction_begin(d->database,&tx,e)||!subscription_write_setup(tx,guard,e)||
       !subscription_effect_scope(tx,guard,e)||
       !source_tx_query(tx,"UPDATE youtube_sources SET scan_lock_until=clock_timestamp()+($3::bigint*interval '1 second')"
         " WHERE id=$1::uuid AND scan_lock_owner=$2 AND isfinite(scan_lock_until) AND scan_lock_until>clock_timestamp()"
         " AND ($4::text IS NULL OR (enabled AND source_type::text=$4 AND source_id=$5))",5,
         (const char *const[]){d->uuid,d->token,ttl,d->worker?d->type:NULL,d->worker?d->id:NULL},&r,e)||
       !vr_db_result_affected_rows(r,&rows))goto done;
    if(rows!=1UL){vr_error_set(e,VR_ERROR_CONFLICT,"YouTube source scan lease lost");goto done;}
    if(!subscription_active(cancel))goto done;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}
    tx=NULL;ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* The finish path has consumed the public claim. Keep its original TTL and
 * scope, but never admit a second finish or replay a lost renewal ACK. */
static bool intake_checkpoint(vr_youtube_subscription_due *d,const atomic_bool *cancel,vr_error *error){
    if (!subscription_active(cancel)) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"YouTube subscription scan interrupted");
        return false;
    }
    if (!d || !d->worker) return true;
    switch (vr_intake_heartbeat_check(&d->intake,cancel)) {
    case VR_INTAKE_WAIT: return true;
    case VR_INTAKE_RENEW: return subscription_renew(d,cancel,error);
    default:
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"YouTube subscription heartbeat held");
        return false;
    }
}
bool vr_youtube_subscription_renew(vr_youtube_subscription_due *d,const atomic_bool *cancel,vr_error *e){
    return subscription_enabled()&&d&&!d->worker&&!d->consumed&&e&&subscription_active(cancel)&&
        manual_scan_continuation(d,cancel)&&subscription_renew(d,cancel,e);
}
bool vr_subscription_worker_renew(const vr_subscription_worker *w,vr_youtube_subscription_due *d,vr_error *e){
    if(!e||!worker_claim(w,d))return false;
    if(subscription_renew(d,w->stop,e))return true;
    d->worker_held=true;return false;
}
static const char subscription_all_failed[]="all YouTube feed fetch attempts failed";
static bool subscription_feed_error(vr_youtube_subscription_due *d,vr_error *e,const char *detail){
    if(d&&d->worker&&detail!=subscription_all_failed){
        d->worker_held=true;return subscription_error(e,VR_ERROR_UNAVAILABLE,detail);
    }
    if(d&&!d->consumed){
        if(d->phase!=VR_SUB_FEED_FAILED){d->phase=VR_SUB_FEED_FAILED;d->failure=detail;}
        if(d->failure)detail=d->failure;
    }
    return subscription_error(e,VR_ERROR_UNAVAILABLE,detail);
}
static bool subscription_item(const vr_youtube_subscription_item *v,bool rss){
    if(!v||v->id[11]!=0||v->nanoseconds>=1000000000U||(rss&&!v->has_date))return false;
    for(size_t i=0;i<11U;i++){
        unsigned char c=(unsigned char)v->id[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
    }
    if(v->has_date){char date[32];if(!scan_epoch_text(v->epoch,v->nanoseconds,date)||date[4]!='-'||
        (strlen(date)!=20U&&strlen(date)!=30U))return false;}
    return true;
}
static bool subscription_attempt(vr_youtube_subscription_due *d,vr_youtube_subscription_phase phase,
    bool success,const vr_youtube_subscription_item *items,size_t n,const atomic_bool *cancel,vr_error *e){
    if(d->phase!=phase||phase>=VR_SUB_FEED_READY||(!success&&n)||(n&&!items)||
       n>200000U-d->input_count||!subscription_active(cancel))
        return subscription_feed_error(d,e,"synthetic YouTube feed event outside qualified bounds");
    if(!subscription_owns(d,e)||!subscription_active(cancel)){
        if(d->worker)d->worker_held=true;
        else{d->phase=VR_SUB_FEED_FAILED;d->failure="YouTube source scan lease lost";}
        return false;
    }
    d->input_count+=n;
    if(success){
        for(size_t i=0;i<n;i++)
            if(!subscription_active(cancel)||!subscription_item(&items[i],phase==VR_SUB_RSS))
                return subscription_feed_error(d,e,"synthetic YouTube feed item outside qualified bounds");
        for(size_t i=0;i<n;i++){
            if(!subscription_active(cancel)||!scan_feed_add(&d->feed,items[i].id,items[i].has_date,
                    items[i].epoch,items[i].nanoseconds,e))
                return subscription_feed_error(d,e,"synthetic YouTube feed assembly failed");
        }
        if(phase!=VR_SUB_RSS)d->any_flat_success=true;
    }
    if(phase==VR_SUB_PRIMARY&&!strcmp(d->type,"channel"))d->phase=VR_SUB_SHORTS;
    else if(phase==VR_SUB_RSS){
        if(!success&&!d->any_flat_success)return subscription_feed_error(d,e,subscription_all_failed);
        d->phase=VR_SUB_FEED_READY; /* preserve RSS order; Rust sorts flat tabs before fallback */
    }else{
        if(!strcmp(d->type,"channel")&&d->feed.count>1U){
            qsort(d->feed.items,d->feed.count,sizeof(*d->feed.items),scan_video_compare);
            if(!scan_feed_resize(&d->feed,d->feed.slot_count,e))
                return subscription_feed_error(d,e,"synthetic YouTube feed assembly failed");
        }
        d->phase=d->feed.count?VR_SUB_FEED_READY:VR_SUB_RSS;
    }
    vr_error_clear(e);return true;
}
bool vr_youtube_subscription_attempt(vr_youtube_subscription_due *d,vr_youtube_subscription_phase phase,
    bool success,const vr_youtube_subscription_item *items,size_t n,const atomic_bool *cancel,vr_error *e){
    return subscription_enabled()&&d&&!d->worker&&!d->consumed&&e&&manual_scan_continuation(d,cancel)&&
        subscription_attempt(d,phase,success,items,n,cancel,e);
}
bool vr_subscription_worker_flat_attempt(const vr_subscription_worker *w,vr_youtube_subscription_due *d,
    vr_youtube_subscription_phase phase,bool success,const vr_youtube_subscription_item *items,size_t n,vr_error *e){
    return e&&worker_claim(w,d)&&!d->direct_scope.flat&&phase<=VR_SUB_SHORTS&&d->phase==phase&&
        (!d->direct_scope.stop||vr_subscription_worker_direct_claim_valid(w,d,e))&&
        subscription_attempt(d,phase,success,items,n,w->stop,e);
}
/* Only canonical whole-second timeouts in this profile. Never forward
 * arbitrary extractor values (which can contain credentials or URLs). */
static const char *flat_socket_timeout(void){
    const char *s=getenv("YTDLP_SOCKET_TIMEOUT_SECONDS");
    if(!s||!*s)return "20";
    size_t n=strnlen(s,4);
    return n<=3&&s[0]!='0'&&strspn(s,"0123456789")==n&&atoi(s)<=240?s:NULL;
}
static bool flat_environment(const vr_subscription_worker *w){
    static const char *const unsupported[]={"YOUTUBE_COOKIE_FILE","YOUTUBE_PROXY",
        "http_proxy","https_proxy","all_proxy","HTTP_PROXY","HTTPS_PROXY","ALL_PROXY"};
    for(size_t i=0;i<sizeof(unsupported)/sizeof(unsupported[0]);i++){
        const char *v=getenv(unsupported[i]);
        if(v&&*v)return false;
    }
    const char *extra=getenv("YOUTUBE_EXTRACTOR_ARGS_JSON"),*ua=getenv("YOUTUBE_USER_AGENT");
    const char *timeout=flat_socket_timeout();
    struct sigaction disposition;
    return w->flat_binary&&w->default_direct&&timeout&&!strcmp(timeout,w->flat_timeout)&&
        (!extra||!*extra||!strcmp(extra,"{}"))&&
        ((!ua&&!w->user_agent)||(ua&&w->user_agent&&!strcmp(ua,w->user_agent)&&*ua&&*ua!='-'))&&
        !sigaction(SIGCHLD,NULL,&disposition)&&disposition.sa_handler==SIG_DFL&&
        !(disposition.sa_flags&SA_NOCLDWAIT);
}
vr_subscription_worker *vr_subscription_worker_create(vr_db_pool *db,const vr_config *config,
    const atomic_bool *stop,vr_error *e){
    if(!db||!config||!config->source_scanner_enabled||!stop||!e||!subscription_active(stop))return NULL;
    const char *proxy=config->youtube_proxy;
    size_t off=0,trimmed=0;
    bool direct=!proxy||(vr_management_trim_unicode_space(proxy,strlen(proxy),&off,&trimmed)&&!trimmed);
    const char *ua=getenv("YOUTUBE_USER_AGENT");
    if(ua){
        size_t n=strnlen(ua,8193U);
        if(n>8192U){vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube RSS user-agent outside qualified bounds");return NULL;}
        for(int32_t i=0;i<(int32_t)n;){
            UChar32 ch;
            U8_NEXT((const uint8_t *)ua,i,(int32_t)n,ch);
            if(ch<0){ua=NULL;break;} /* Rust env::var also falls back on invalid UTF-8. */
        }
        for(size_t i=0;ua&&i<n;i++){
            unsigned char ch=(unsigned char)ua[i];
            if((ch<32U&&ch!=9U)||ch==127U){
                vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube RSS user-agent outside qualified bounds");return NULL;
            }
        }
    }
    if(!vr_curl_runtime_init(e))return NULL;
    vr_subscription_worker *w=calloc(1,sizeof(*w));
    if(w&&ua)w->user_agent=strdup(ua);
    if(!w||(ua&&!w->user_agent)){
        free(w);vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate YouTube subscription owner");return NULL;
    }
    w->database=db;w->stop=stop;w->default_direct=direct;
    const char *binary=config->download_binary,*timeout=flat_socket_timeout();
    if(binary&&binary[0]=='/'&&strnlen(binary,PATH_MAX)<PATH_MAX&&timeout&&
       (!config->youtube_cookie_file||!*config->youtube_cookie_file)){
        w->flat_binary=strdup(binary);
        if(!w->flat_binary){
            vr_subscription_worker_destroy(w);
            vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate YouTube flat owner");return NULL;
        }
        memcpy(w->flat_timeout,timeout,strlen(timeout)+1U);
    }
    return w;
}
void vr_subscription_worker_destroy(vr_subscription_worker *w){
    if(w){free(w->flat_binary);free(w->user_agent);free(w);}
}
static vr_subscription_scope_result worker_scope_settings(const vr_subscription_worker *w,
    const subscription_direct_guard *guard,bool pause,vr_error *e){
    if(!e||!worker_active(w))return VR_SUB_SCOPE_HELD;
    vr_error_clear(e);
    vr_db_transaction *tx=NULL;vr_subscription_scope_result status=VR_SUB_SCOPE_ERROR;
    if(vr_db_transaction_begin(w->database,&tx,e)&&subscription_timeout(tx,e))
        status=subscription_scope_read(tx,guard,pause,false,NULL,e);
    if(tx)vr_db_transaction_rollback(tx);
    return status;
}
static vr_subscription_scope_result worker_direct_settings(const vr_subscription_worker *w,bool pause,vr_error *e){
    if(!w)return VR_SUB_SCOPE_HELD;
    const subscription_direct_guard guard={.stop=w->stop,.default_direct=w->default_direct};
    return worker_scope_settings(w,&guard,pause,e);
}
vr_subscription_scope_result vr_subscription_worker_list_direct(const vr_subscription_worker *w,
    vr_youtube_subscription_ids *out,vr_error *e){
    vr_subscription_scope_result scope=worker_direct_settings(w,true,e);
    if(scope!=VR_SUB_SCOPE_READY)return scope;
    return subscription_scope_result(subscription_list(w->database,w->stop,out,false,e));
}
bool vr_subscription_worker_direct_claim_valid(const vr_subscription_worker *w,vr_youtube_subscription_due *d,vr_error *e){
    if(!e||!worker_claim(w,d)||!d->direct_scope.stop)return false;
    if(worker_scope_settings(w,&d->direct_scope,false,e)==VR_SUB_SCOPE_READY&&
       subscription_owns(d,e)&&worker_active(w))return true;
    d->worker_held=true;
    if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube subscription direct claim held");
    return false;
}

static bool flat_process_active(flat_process_control *flat,vr_error *e){
    const vr_subscription_worker *w=flat->worker;
    vr_youtube_subscription_due *d=flat->claim;
    double now=monotonic_seconds();
    if(now<=0||!worker_claim(w,d))return false;
    if(now>=flat->heartbeat_at){
        if(!vr_subscription_worker_renew(w,d,e))return false;
        flat->heartbeat_at=now+(double)(d->ttl/3>60?60:d->ttl/3);
    }
    if(now>=flat->probe_at){
        if(!vr_subscription_worker_direct_claim_valid(w,d,e))return false;
        flat->probe_at=now+1.0;
    }
    return worker_active(w);
}

vr_source_provider_outcome vr_subscription_worker_execute_direct_flat(const vr_subscription_worker *w,
    vr_youtube_subscription_due *d,vr_error *e){
    if(!e||!worker_claim(w,d)||d->direct_scope.flat!=w||
       (d->phase!=VR_SUB_PRIMARY&&d->phase!=VR_SUB_SHORTS))return VR_SOURCE_PROVIDER_HELD;
    vr_error_clear(e);
    vr_source_provider_outcome result=VR_SOURCE_PROVIDER_HELD;
    vr_youtube_subscription_intent intent={0};
    vr_source_provider_feed feed={0};
    vr_source_provider_delivery delivery={.kind=VR_SOURCE_PROVIDER_FLAT};
    char *output=NULL;
    flat_process_control flat={.worker=w,.claim=d};
    if(!subscription_view(d,&intent))goto done;
    /* Fixed argv, not a shell. Ignore local config, plugins and cache. No
     * playlist limit: dedupe and apply the intake limit only after both tabs. */
    char *argv[]={w->flat_binary,"--ignore-config","--flat-playlist","--dump-json",
        "--no-warnings","--no-playlist-reverse","--no-plugin-dirs","--no-cache-dir",
        "--retries","3","--fragment-retries","3","--user-agent",
        w->user_agent?w->user_agent:(char *)source_default_user_agent,
        "--socket-timeout",(char *)w->flat_timeout,NULL,NULL,NULL,NULL,NULL};
    size_t n=sizeof(argv)/sizeof(*argv)-5U; /* optional pair, --, URL, terminator */
    if(d->direct_scope.compatibility){
        argv[n++]="--extractor-args";
        argv[n++]="youtube:player_client=default,web_embedded";
    }
    argv[n++]="--";argv[n++]=intent.derived_url;
    vr_source_args args={.items=argv,.count=n}; /* borrowed for this call */
    delivery.transfer_completed=run_source_process_controlled(&args,VR_YOUTUBE_SCAN_OUTPUT_LIMIT,
        VR_YOUTUBE_SCAN_TIMEOUT_SECONDS,"yt-dlp source scan exceeded 4 minutes",VR_ERROR_UNAVAILABLE,
        "YouTube feed exceeded size budget",&output,&delivery.body_length,&delivery.process_exit_code,NULL,&flat,e);
    if(!delivery.transfer_completed&&!flat.failed)goto done;
    if(!vr_subscription_worker_direct_claim_valid(w,d,e))goto done;
    delivery.body=(const unsigned char *)output;
    result=vr_source_provider_decode(&delivery,NULL,w->stop,&feed,NULL);
    if((result==VR_SOURCE_PROVIDER_OK||result==VR_SOURCE_PROVIDER_FAILED)&&
       (!vr_subscription_worker_direct_claim_valid(w,d,e)||
        !subscription_attempt(d,intent.phase,result==VR_SOURCE_PROVIDER_OK,feed.items,feed.count,w->stop,e)))
        result=VR_SOURCE_PROVIDER_HELD;
done:
    vr_source_provider_feed_clear(&feed);free(output);
    if(result!=VR_SOURCE_PROVIDER_OK&&result!=VR_SOURCE_PROVIDER_FAILED){
        d->worker_held=true;
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube direct flat enumeration held");
    }
    return result;
}
typedef struct {
    const vr_subscription_worker *w;
    vr_youtube_subscription_due *claim;
    vr_error *error;
} worker_rss_probe;
static bool worker_rss_owned(const worker_rss_probe *p){
    return worker_claim(p->w,p->claim)&&p->claim->phase==VR_SUB_RSS&&
        p->claim->rss_started&&
        (p->claim->direct_scope.stop?vr_subscription_worker_direct_claim_valid(p->w,p->claim,p->error):
          subscription_owns(p->claim,p->error)&&worker_active(p->w));
}
static bool worker_rss_allow_socket(void *opaque){
    worker_rss_probe *p=opaque;
    return (p->claim->direct_scope.stop||worker_direct_settings(p->w,false,p->error)==VR_SUB_SCOPE_READY)&&
        worker_rss_owned(p);
}
vr_source_provider_outcome vr_subscription_worker_execute_direct_rss(const vr_subscription_worker *w,
    vr_youtube_subscription_due *d,vr_error *e){
    if(!e||!worker_claim(w,d)||d->phase!=VR_SUB_RSS||d->rss_started)return VR_SOURCE_PROVIDER_HELD;
    vr_error_clear(e);
    /* Wrong mode never spends an RSS attempt. A direct-scoped owner cannot
     * change adapters or continue following any uncertain observation. */
    if(worker_direct_settings(w,false,e)!=VR_SUB_SCOPE_READY){
        if(d->direct_scope.stop)d->worker_held=true;
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube RSS direct mode is not selected");
        return VR_SOURCE_PROVIDER_HELD;
    }
    d->rss_started=true;
    worker_rss_probe probe={w,d,e};
    vr_source_provider_outcome result=VR_SOURCE_PROVIDER_HELD;
    vr_youtube_subscription_intent intent={0};
    vr_catalog_addresses dns={0};
    struct sockaddr_storage addrs[VR_CATALOG_DNS_MAX]={0};
    vr_source_provider_delivery delivery={.kind=VR_SOURCE_PROVIDER_RSS};
    vr_source_provider_feed feed={0};unsigned char *body=NULL;
    if(!subscription_view(d,&intent)||!subscription_renew(d,w->stop,e)||!worker_rss_owned(&probe))goto done;
    int64_t start=vr_youtube_direct_rss_clock();
    if(start<0||start>INT64_MAX-20000)goto done;
    if(!vr_catalog_dns_resolve("www.youtube.com",443,w->stop,&dns)||
       !worker_rss_owned(&probe))goto done;
    if(dns.result==VR_CATALOG_DNS_OK){
        if(!dns.count||dns.count>VR_CATALOG_DNS_MAX)goto done;
        for(uint32_t i=0;i<dns.count;i++){
            if(!vr_catalog_public(&dns.addresses[i]))goto done;
            if(dns.addresses[i].family==4U){
                struct sockaddr_in a={.sin_family=AF_INET,.sin_port=htons(443)};
                memcpy(&a.sin_addr,dns.addresses[i].bytes,sizeof(a.sin_addr));memcpy(&addrs[i],&a,sizeof(a));
            }else if(dns.addresses[i].family==6U){
                struct sockaddr_in6 a={.sin6_family=AF_INET6,.sin6_port=htons(443)};
                memcpy(&a.sin6_addr,dns.addresses[i].bytes,sizeof(a.sin6_addr));memcpy(&addrs[i],&a,sizeof(a));
            }else goto done;
        }
        if(vr_youtube_direct_rss_transport(&intent,addrs,dns.count,start+20000,w->stop,w->user_agent,
            worker_rss_allow_socket,&probe,&delivery,&body)==RSS_HELD)goto done;
    }else if(dns.count||(dns.result!=VR_CATALOG_DNS_FAILED&&dns.result!=VR_CATALOG_DNS_EMPTY))goto done;
    if(!worker_rss_owned(&probe))goto done;
    result=vr_source_provider_decode(&delivery,NULL,w->stop,&feed,NULL);
    if(result!=VR_SOURCE_PROVIDER_OK&&result!=VR_SOURCE_PROVIDER_FAILED){result=VR_SOURCE_PROVIDER_HELD;goto done;}
    /* The attempt rechecks the exact live row after decode. A known
     * all-provider failure is an applied terminal event, not a hold. */
    if(d->direct_scope.stop&&!worker_rss_owned(&probe)){result=VR_SOURCE_PROVIDER_HELD;goto done;}
    if(!subscription_attempt(d,VR_SUB_RSS,result==VR_SOURCE_PROVIDER_OK,feed.items,feed.count,w->stop,e)&&
       (d->worker_held||d->failure!=subscription_all_failed))result=VR_SOURCE_PROVIDER_HELD;
 done:
    vr_source_provider_feed_clear(&feed);free(body);
    if(result==VR_SOURCE_PROVIDER_HELD){
        d->worker_held=true;
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube direct RSS transport held");
    }
    return result;
}
static bool subscription_report(const vr_youtube_subscription_due *d,size_t discovered,size_t duplicates,
    const char *const created[],size_t created_count,const char *const started[],size_t started_count,
    char **json,size_t *length,vr_error *e){
    vr_json_document *doc=NULL;size_t sizes[200],starts[200];bool ok=false;
    for(size_t i=0;i<created_count;i++)sizes[i]=strlen(created[i]);
    for(size_t i=0;i<started_count;i++)starts[i]=strlen(started[i]);
    if(vr_json_parse("{}",2U,2U,&doc,e)&&vr_json_object_set_string(doc,"source_id",d->uuid,36U,e)&&
       vr_json_object_set_i64(doc,"discovered",(int64_t)discovered,e)&&
       vr_json_object_set_i64(doc,"created",(int64_t)created_count,e)&&
       vr_json_object_set_i64(doc,"duplicated",(int64_t)duplicates,e)&&
       vr_json_object_set_i64(doc,"pipelines_started",(int64_t)started_count,e)&&
       vr_json_object_set_string_array(doc,"created_task_ids",created,sizes,created_count,e)&&
       vr_json_object_set_string_array(doc,"started_pipeline_job_ids",started,starts,started_count,e)&&
       vr_json_write(doc,json,length,e))ok=true;
    vr_json_document_free(doc);return ok;
}
static bool subscription_finish_impl(const vr_subscription_worker *w,vr_youtube_subscription_due *d,const atomic_bool *cancel,
    char **json,size_t *length,vr_youtube_subscription_finish_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SUB_FINISH_HELD;
    if(json)*json=NULL;
    if(length)*length=0;
    if(!d||d->consumed||!e||!json||!length)return false;
    const subscription_direct_guard *guard=d->direct_scope.stop?&d->direct_scope:NULL;
    if(w){
        if(!worker_claim(w,d)||(d->phase!=VR_SUB_FEED_READY&&
           !(d->phase==VR_SUB_FEED_FAILED&&d->failure==subscription_all_failed))||
           !(guard?vr_subscription_worker_direct_claim_valid(w,d,e):subscription_owns(d,e))||
           !subscription_active(cancel))return false;
    }else if(!subscription_enabled()||d->worker||!manual_scan_continuation(d,cancel))return false;
    vr_error_clear(e);d->consumed=true;
    char created_ids[200][37],started_ids[200][37];const char *created[200],*started[200];
    size_t discovered=0,duplicates=0,created_count=0,started_count=0,selected=0;
    bool feed_completed=d->phase==VR_SUB_FEED_READY,succeeded=false;
    /* Even if history settles, a later intake/DB/lease failure can hide
     * an uncertain per-item receipt. Only the completely known all-feed
     * failure has no item side effect and is safe to advance in the tick. */
    bool known_feed_failure=d->phase==VR_SUB_FEED_FAILED&&d->failure&&
        !strcmp(d->failure,"all YouTube feed fetch attempts failed");
    char enqueue_error[1001]="";const char *failure=NULL;
    if(!feed_completed){failure=d->failure?d->failure:"YouTube source scan interrupted";goto settle;}
    discovered=d->feed.count;
    if(!subscription_active(cancel)||!subscription_owns(d,e)){failure="YouTube source scan lease lost or interrupted";goto settle;}
    if(!source_scan_mark_existing(d->database,&d->feed,d,cancel,e)){failure="YouTube source scan dedupe failed";goto settle;}
    for(size_t i=0;i<d->feed.count;i++)if(d->feed.items[i].ingested)++duplicates;
    for(size_t i=0;i<d->feed.count&&selected<d->limit;i++){
        vr_scan_video *entry=&d->feed.items[i];if(entry->ingested)continue;
        if(!intake_checkpoint(d,cancel,e)||!subscription_owns(d,e)){failure="YouTube source scan lease lost or interrupted";goto settle;}
        ++selected;bool duplicate=false,flow=false;char task[37],workflow[37];char *start_error=NULL;
        if(!scan_create_task(d->database,d->uuid,d->token,entry->id,d->license,d->proof,d->auto_process,
             entry->has_published_at,entry->published_at,entry->published_nanoseconds,&duplicate,task,workflow,&flow,&start_error,true,
             w?d->type:NULL,w?d->id:NULL,guard,e)){
            free(start_error);failure=e->code==VR_ERROR_CONFLICT?"YouTube source scan lease lost":"YouTube source intake failed";goto settle;
        }
        if(duplicate)++duplicates;
        else{
            memcpy(created_ids[created_count],task,37U);created[created_count]=created_ids[created_count];++created_count;
            if(flow){memcpy(started_ids[started_count],workflow,37U);started[started_count]=started_ids[started_count];++started_count;}
        }
        if(start_error){
            /* Source records last enqueue failure; do not echo backend/SQL
             * or arbitrary provider text. Exact historical detail held. */
            (void)snprintf(enqueue_error,sizeof(enqueue_error),"%s: start pipeline failed: database error",entry->id);
            free(start_error);
        }
    }
    if(!intake_checkpoint(d,cancel,e)||!subscription_owns(d,e)){failure="YouTube source scan lease lost or interrupted";goto settle;}
    if(!subscription_report(d,discovered,duplicates,created,created_count,started,started_count,json,length,e)){
        failure="YouTube source scan report failed";goto settle;
    }
    succeeded=true;
settle:
    {
        vr_error original=*e,finish_error={0};
        if(w&&(!subscription_active(cancel)||(failure&&!known_feed_failure))){
            free(*json);*json=NULL;*length=0;return false;
        }
        if(!source_scan_finish(d->database,d->uuid,d->token,feed_completed,discovered,created_count,duplicates,started_count,
           failure?failure:enqueue_error[0]?enqueue_error:NULL,true,w?d->type:NULL,w?d->id:NULL,guard,&finish_error)){
            succeeded=false;*e=finish_error;
        }else{
            if(outcome)*outcome=succeeded?VR_SUB_FINISH_SUCCEEDED:
                known_feed_failure?VR_SUB_FINISH_FAILED:VR_SUB_FINISH_HELD;
            if(!succeeded){*e=original;if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",failure?failure:"YouTube source scan failed");}
        }
    }
    if(!succeeded){free(*json);*json=NULL;*length=0;}else vr_error_clear(e);
    return succeeded;
}
bool vr_youtube_subscription_finish(vr_youtube_subscription_due *d,const atomic_bool *cancel,
    char **json,size_t *length,vr_error *e){
    return subscription_finish_impl(NULL,d,cancel,json,length,NULL,e);
}
vr_youtube_subscription_finish_outcome vr_youtube_subscription_finish_owned(
    vr_youtube_subscription_due *d,const atomic_bool *cancel,char **json,size_t *length,vr_error *e){
    if(!json||*json||!length)return VR_SUB_FINISH_HELD;
    vr_youtube_subscription_finish_outcome outcome=VR_SUB_FINISH_HELD;
    (void)subscription_finish_impl(NULL,d,cancel,json,length,&outcome,e);
    return outcome;
}
vr_youtube_subscription_finish_outcome vr_subscription_worker_finish(const vr_subscription_worker *w,
    vr_youtube_subscription_due *d,char **json,size_t *length,vr_error *e){
    if(!w||!json||*json||!length)return VR_SUB_FINISH_HELD;
    vr_youtube_subscription_finish_outcome outcome=VR_SUB_FINISH_HELD;
    (void)subscription_finish_impl(w,d,w->stop,json,length,&outcome,e);
    return outcome;
}
void vr_youtube_subscription_free(vr_youtube_subscription_due *d){
    if(d){scan_feed_clear(&d->feed);if(d->proof){vr_crypto_clear(d->proof,strlen(d->proof));free(d->proof);}
        vr_crypto_clear(d,sizeof(*d));free(d);}
}
