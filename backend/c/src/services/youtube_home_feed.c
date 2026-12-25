#define _GNU_SOURCE

#include "videoroll/youtube_home_feed.h"
#include "videoroll/youtube_home_browse.h"
#include "yyjson.h"
#include <unicode/utypes.h>
#include <unicode/utf8.h>

#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"

#include <curl/curl.h>
#include <openssl/evp.h>

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VR_YOUTUBE_HOME_RESPONSE_LIMIT (12U * 1024U * 1024U)
#define VR_YOUTUBE_HOME_MAX_TOKENS 50U
#define VR_YOUTUBE_HOME_MAX_DEPTH 75U

static const char vr_youtube_origin[] = "https://www.youtube.com";
static const char vr_youtube_api_key[] = "AIzaSyAO_FJ2SlqU8Q4STEHLGCilw_Y9_11qcW8";
static const char vr_youtube_client_version[] = "2.20260206.01.00";
static const char vr_youtube_user_agent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/125.0.0.0 Safari/537.36";

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    size_t maximum;
    bool exceeded;
} vr_home_buffer;

typedef struct {
    char client_version[512];
    char visitor[1024];
    char os_name[256];
    char os_version[256];
    char browser_name[256];
    char browser_version[256];
    char device_make[256];
    char device_model[256];
    char timezone[256];
    char api_key[1024];
} vr_home_session;

static bool reserve(vr_home_buffer *buffer, size_t extra) {
    size_t wanted;
    size_t capacity;
    char *resized;
    if (extra > SIZE_MAX - buffer->length - 1U) return false;
    wanted = buffer->length + extra + 1U;
    if (buffer->maximum != 0U && wanted - 1U > buffer->maximum) {
        buffer->exceeded = true;
        return false;
    }
    if (wanted <= buffer->capacity) return true;
    capacity = buffer->capacity == 0U ? 256U : buffer->capacity;
    while (capacity < wanted) {
        if (capacity > SIZE_MAX / 2U) {
            capacity = wanted;
            break;
        }
        capacity *= 2U;
    }
    resized = realloc(buffer->data, capacity);
    if (resized == NULL) return false;
    buffer->data = resized;
    buffer->capacity = capacity;
    return true;
}

static bool append_bytes(vr_home_buffer *buffer, const char *text, size_t length) {
    if (!reserve(buffer, length)) return false;
    if (length != 0U) memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool append_text(vr_home_buffer *buffer, const char *text) {
    return append_bytes(buffer, text, strlen(text));
}

static bool append_json_string(vr_home_buffer *buffer, const char *text) {
    static const char hex[] = "0123456789abcdef";
    const unsigned char *cursor = (const unsigned char *)text;
    if (!append_text(buffer, "\"")) return false;
    while (*cursor != 0U) {
        unsigned char byte = *cursor++;
        char escaped[6];
        if (byte == (unsigned char)'"' || byte == (unsigned char)'\\') {
            escaped[0] = '\\';
            escaped[1] = (char)byte;
            if (!append_bytes(buffer, escaped, 2U)) return false;
        } else if (byte < 0x20U) {
            escaped[0] = '\\';
            escaped[1] = 'u';
            escaped[2] = '0';
            escaped[3] = '0';
            escaped[4] = hex[byte >> 4U];
            escaped[5] = hex[byte & 0x0FU];
            if (!append_bytes(buffer, escaped, sizeof(escaped))) return false;
        } else if (!append_bytes(buffer, (const char *)&byte, 1U)) {
            return false;
        }
    }
    return append_text(buffer, "\"");
}

static void buffer_clear(vr_home_buffer *buffer) {
    free(buffer->data);
    memset(buffer, 0, sizeof(*buffer));
}

static size_t http_write(char *data, size_t size, size_t count, void *userdata) {
    vr_home_buffer *buffer = userdata;
    size_t length;
    if (size != 0U && count > SIZE_MAX / size) return 0U;
    length = size * count;
    return append_bytes(buffer, data, length) ? length : 0U;
}

static bool set_curl_option(CURLcode result, vr_error *error) {
    if (result == CURLE_OK) return true;
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube browse request failed");
    return false;
}

static bool http_request(const char *url, const char *proxy, bool post,
                         const char *body, size_t body_length,
                         const char *const headers[], size_t header_count,
                         vr_home_buffer *response_body, long *status,
                         vr_error *error) {
    CURL *client = NULL;
    struct curl_slist *header_list = NULL;
    size_t index;
    CURLcode result;
    bool succeeded = false;
    *status = 0L;
    if (!vr_curl_runtime_init(error)) return false;
    client = curl_easy_init();
    if (client == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to create YouTube HTTP client");
        goto done;
    }
    for (index = 0U; index < header_count; ++index) {
        struct curl_slist *next = curl_slist_append(header_list, headers[index]);
        if (next == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube HTTP headers");
            goto done;
        }
        header_list = next;
    }
    if (!set_curl_option(curl_easy_setopt(client, CURLOPT_URL, url), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_PROTOCOLS_STR, "https,http"), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_FOLLOWLOCATION, 0L), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_TIMEOUT_MS, 20000L), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT_MS, 10000L), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_USERAGENT,
                                          vr_youtube_user_agent), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_WRITEFUNCTION, http_write), error) ||
        !set_curl_option(curl_easy_setopt(client, CURLOPT_WRITEDATA,
                                          response_body), error)) goto done;
    if (header_list != NULL &&
        !set_curl_option(curl_easy_setopt(client, CURLOPT_HTTPHEADER, header_list), error)) goto done;
    if (proxy != NULL && proxy[0] != '\0' &&
        !set_curl_option(curl_easy_setopt(client, CURLOPT_PROXY, proxy), error)) goto done;
    if (post) {
        if ((uint64_t)body_length > (uint64_t)INT64_MAX) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube browse request is oversized");
            goto done;
        }
        if (!set_curl_option(curl_easy_setopt(client, CURLOPT_POST, 1L), error) ||
            !set_curl_option(curl_easy_setopt(client, CURLOPT_POSTFIELDS, body), error) ||
            !set_curl_option(curl_easy_setopt(client, CURLOPT_POSTFIELDSIZE_LARGE,
                                              (curl_off_t)body_length), error)) goto done;
    } else if (!set_curl_option(curl_easy_setopt(client, CURLOPT_HTTPGET, 1L), error)) {
        goto done;
    }
    result = curl_easy_perform(client);
    if (curl_easy_getinfo(client, CURLINFO_RESPONSE_CODE, status) != CURLE_OK) *status = 0L;
    if (result != CURLE_OK) {
        if (response_body->exceeded) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "youtube home browse response too large");
        } else {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "youtube home browse request failed");
        }
        goto done;
    }
    succeeded = true;
    vr_error_clear(error);

done:
    if (header_list != NULL) curl_slist_free_all(header_list);
    if (client != NULL) curl_easy_cleanup(client);
    return succeeded;
}

static char *joined_url(const char *base, const char *path) {
    size_t base_length = strlen(base);
    size_t path_length = strlen(path);
    char *result;
    if (base_length > SIZE_MAX - path_length - 1U) return NULL;
    result = malloc(base_length + path_length + 1U);
    if (result == NULL) return NULL;
    memcpy(result, base, base_length);
    memcpy(result + base_length, path, path_length + 1U);
    return result;
}

static bool host_is_loopback(const char *host) {
    return host != NULL &&
           (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0 ||
            strcmp(host, "::1") == 0 || strcmp(host, "[::1]") == 0);
}

static bool home_base(char **base, vr_error *error) {
    const char *override = getenv("VIDEOROLL_V2_TEST_YOUTUBE_HOME_BASE");
    static const char default_base[] = "https://www.youtube.com";
    CURLU *url = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *password = NULL;
    char *path = NULL;
    char *query = NULL;
    char *fragment = NULL;
    char *copy = NULL;
    size_t length;
    bool allowed;
    *base = NULL;
    if (override == NULL) {
        *base = strdup(default_base);
        if (*base == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube origin");
            return false;
        }
        return true;
    }
    if (getenv("VIDEOROLL_V2_ALLOW_TEST_YOUTUBE_HOME_LOOPBACK") == NULL ||
        strcmp(getenv("VIDEOROLL_V2_ALLOW_TEST_YOUTUBE_HOME_LOOPBACK"), "true") != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "YouTube mock override requires explicit test guard");
        return false;
    }
    if (!vr_curl_runtime_init(error)) return false;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube mock base");
        goto done;
    }
    if (curl_url_set(url, CURLUPART_URL, override, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube mock base invalid");
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    (void)curl_url_get(url, CURLUPART_PATH, &path, 0U);
    (void)curl_url_get(url, CURLUPART_QUERY, &query, 0U);
    (void)curl_url_get(url, CURLUPART_FRAGMENT, &fragment, 0U);
    allowed = strcmp(scheme, "http") == 0 && host_is_loopback(host) &&
              (user == NULL || user[0] == '\0') && password == NULL &&
              (query == NULL || query[0] == '\0') &&
              (fragment == NULL || fragment[0] == '\0') &&
              (path == NULL || path[0] == '\0' || strcmp(path, "/") == 0);
    if (!allowed) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "YouTube home mock must be loopback HTTP root");
        goto done;
    }
    length = strlen(override);
    while (length > 0U && override[length - 1U] == '/') --length;
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube mock base");
        goto done;
    }
    memcpy(copy, override, length);
    copy[length] = '\0';
    *base = copy;
    copy = NULL;

done:
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(password);
    curl_free(path);
    curl_free(query);
    curl_free(fragment);
    if (url != NULL) curl_url_cleanup(url);
    free(copy);
    return *base != NULL;
}

static bool name_char_allowed(unsigned char byte) {
    return (byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
           (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
           (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
           byte == (unsigned char)'-' || byte == (unsigned char)'_' ||
           byte == (unsigned char)'.';
}

static bool cookie_value_has_control(const char *value, size_t length) {
    size_t index;
    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)value[index];
        if (byte < 0x20U || byte == 0x7fU) return true;
        if (byte == 0xc2U && index + 1U < length) {
            unsigned char next = (unsigned char)value[index + 1U];
            if (next >= 0x80U && next <= 0x9fU) return true;
        }
    }
    return false;
}

static const char *cookie_lookup(const char *cookies, const char *name) {
    size_t name_length = strlen(name);
    const char *cursor = cookies;
    while (cursor != NULL && *cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t length = end == NULL ? strlen(cursor) : (size_t)(end - cursor);
        size_t start = 0U;
        size_t stop = length;
        while (start < stop && isspace((unsigned char)cursor[start])) ++start;
        while (stop > start && isspace((unsigned char)cursor[stop - 1U])) --stop;
        if (stop - start > name_length &&
            memcmp(cursor + start, name, name_length) == 0 &&
            cursor[start + name_length] == '=') return cursor + start + name_length + 1U;
        cursor = end == NULL ? NULL : end + 1U;
    }
    return NULL;
}

static bool domain_for_youtube(const char *domain, size_t length) {
    static const char root[] = "youtube.com";
    size_t start = 0U;
    while (start < length && domain[start] == '.') ++start;
    domain += start;
    length -= start;
    if (length == sizeof(root) - 1U && memcmp(domain, root, length) == 0) return true;
    return length > sizeof(root) &&
           memcmp(domain + length - (sizeof(root) - 1U), root,
                  sizeof(root) - 1U) == 0 &&
           domain[length - sizeof(root)] == '.';
}

static bool cookie_header(const char *raw, char **header, vr_error *error) {
    vr_home_buffer result = {0};
    char **names = NULL;
    size_t name_count = 0U;
    size_t name_capacity = 0U;
    const char *line = raw;
    *header = NULL;
    while (line != NULL && *line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_length = end == NULL ? strlen(line) : (size_t)(end - line);
        const char *fields[7] = {0};
        size_t field_lengths[7] = {0};
        size_t field_count = 0U;
        size_t cursor = 0U;
        bool tabs = memchr(line, '\t', line_length) != NULL;
        if (line_length >= 10U && memcmp(line, "#HttpOnly_", 10U) == 0) {
            cursor = 10U;
            line_length -= 10U;
            line += 10U;
        } else if (line_length == 0U || line[0] == '#') {
            line = end == NULL ? NULL : end + 1U;
            continue;
        }
        if (tabs) {
            size_t start = 0U;
            for (cursor = 0U; cursor <= line_length && field_count < 7U; ++cursor) {
                if (cursor == line_length || line[cursor] == '\t') {
                    fields[field_count] = line + start;
                    field_lengths[field_count] = cursor - start;
                    ++field_count;
                    start = cursor + 1U;
                }
            }
            if (cursor <= line_length) field_count = 8U;
        }
        if (field_count == 7U && domain_for_youtube(fields[0], field_lengths[0])) {
            const char *name = fields[5];
            const char *value = fields[6];
            size_t name_length = field_lengths[5];
            size_t value_length = field_lengths[6];
            size_t index;
            bool allowed_name = name_length != 0U;
            bool allowed_value = !cookie_value_has_control(value, value_length);
            bool duplicate = false;
            for (index = 0U; index < name_length; ++index)
                allowed_name = allowed_name && name_char_allowed((unsigned char)name[index]);
            for (index = 0U; index < value_length; ++index) {
                unsigned char byte = (unsigned char)value[index];
                if (byte == (unsigned char)';') allowed_value = false;
            }
            for (index = 0U; index < name_count; ++index) {
                if (strlen(names[index]) == name_length &&
                    memcmp(names[index], name, name_length) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (allowed_name && allowed_value && !duplicate) {
                char *name_copy;
                char **resized;
                name_copy = malloc(name_length + 1U);
                if (name_copy == NULL) goto allocation_error;
                memcpy(name_copy, name, name_length);
                name_copy[name_length] = '\0';
                if (name_count == name_capacity) {
                    size_t next_capacity = name_capacity == 0U ? 16U : name_capacity * 2U;
                    resized = realloc(names, next_capacity * sizeof(*names));
                    if (resized == NULL) {
                        free(name_copy);
                        goto allocation_error;
                    }
                    names = resized;
                    name_capacity = next_capacity;
                }
                names[name_count++] = name_copy;
                if (result.length != 0U && !append_text(&result, "; ")) goto allocation_error;
                if (!append_bytes(&result, name, name_length) ||
                    !append_text(&result, "=") || !append_bytes(&result, value, value_length))
                    goto allocation_error;
            }
        }
        line = end == NULL ? NULL : end + 1U;
    }
    if (result.length == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "youtube cookies are empty or do not match youtube.com");
        goto done;
    }
    *header = result.data;
    result.data = NULL;
    buffer_clear(&result);
    while (name_count > 0U) free(names[--name_count]);
    free(names);
    return true;

allocation_error:
    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to prepare YouTube cookie header");
done:
    while (name_count > 0U) free(names[--name_count]);
    free(names);
    buffer_clear(&result);
    return false;
}

static vr_json_value path_value(const vr_json_document *document, vr_json_value root,
                                const char *path) {
    char segment[96];
    size_t cursor = 0U;
    vr_json_value current = root;
    if (path == NULL) return NULL;
    while (path[cursor] != '\0') {
        size_t length = 0U;
        if (path[cursor] == '/') ++cursor;
        while (path[cursor] != '\0' && path[cursor] != '/') {
            if (length + 1U >= sizeof(segment)) return NULL;
            segment[length++] = path[cursor++];
        }
        segment[length] = '\0';
        if (length != 0U) {
            if (vr_json_value_is_array(document, current)) {
                char *end = NULL;
                unsigned long long array_index;
                errno = 0;
                array_index = strtoull(segment, &end, 10);
                if (errno != 0 || end == segment || *end != '\0' ||
                    array_index > (unsigned long long)SIZE_MAX) return NULL;
                current = vr_json_array_get_value(document, current,
                                                  (size_t)array_index);
            } else {
                current = vr_json_object_get_value(document, current, segment);
            }
        }
        if (current == NULL) return NULL;
    }
    return current;
}

static bool value_string(const vr_json_document *document, vr_json_value value,
                         const char **text, size_t *length) {
    return vr_json_value_is_string(document, value, text, length);
}

static bool string_path(const vr_json_document *document, vr_json_value root,
                        const char *path, const char **text, size_t *length) {
    return value_string(document, path_value(document, root, path), text, length);
}

static void copy_default(char *destination, size_t capacity,
                         const char *source, size_t length, const char *fallback) {
    size_t copy_length = length;
    if (source == NULL || length == 0U) {
        source = fallback;
        copy_length = strlen(fallback);
    }
    if (capacity == 0U) return;
    if (copy_length >= capacity) copy_length = capacity - 1U;
    memcpy(destination, source, copy_length);
    destination[copy_length] = '\0';
}

static void session_from_sw(const char *sw_data, const char *cookies,
                            const char *timezone, vr_home_session *session) {
    vr_json_document *document = NULL;
    vr_json_value root = NULL;
    vr_json_value ytcfg;
    vr_json_value device;
    const char *value = NULL;
    size_t length = 0U;
    char *sw_json = NULL;
    static const char prefix[] = ")]}'";
    size_t sw_length = strlen(sw_data);
    memset(session, 0, sizeof(*session));
    copy_default(session->client_version, sizeof(session->client_version), NULL, 0U,
                 vr_youtube_client_version);
    copy_default(session->visitor, sizeof(session->visitor), NULL, 0U, "visitor");
    copy_default(session->os_name, sizeof(session->os_name), NULL, 0U, "Windows");
    copy_default(session->os_version, sizeof(session->os_version), NULL, 0U, "10.0");
    copy_default(session->browser_name, sizeof(session->browser_name), NULL, 0U, "Chrome");
    copy_default(session->browser_version, sizeof(session->browser_version), NULL, 0U,
                 "125.0.0.0");
    copy_default(session->device_make, sizeof(session->device_make), NULL, 0U, "");
    copy_default(session->device_model, sizeof(session->device_model), NULL, 0U, "");
    copy_default(session->timezone, sizeof(session->timezone), timezone,
                 timezone == NULL ? 0U : strlen(timezone), "UTC");
    copy_default(session->api_key, sizeof(session->api_key), NULL, 0U, vr_youtube_api_key);
    {
        const char *visitor = cookie_lookup(cookies, "VISITOR_INFO1_LIVE");
        if (visitor != NULL) {
            const char *end = strchr(visitor, ';');
            size_t visitor_length = end == NULL ? strlen(visitor) : (size_t)(end - visitor);
            copy_default(session->visitor, sizeof(session->visitor), visitor,
                         visitor_length, "visitor");
        }
    }
    if (sw_length < sizeof(prefix) - 1U ||
        memcmp(sw_data, prefix, sizeof(prefix) - 1U) != 0) return;
    sw_json = malloc(sw_length - (sizeof(prefix) - 1U) + 1U);
    if (sw_json == NULL) return;
    memcpy(sw_json, sw_data + sizeof(prefix) - 1U,
           sw_length - (sizeof(prefix) - 1U));
    sw_json[sw_length - (sizeof(prefix) - 1U)] = '\0';
    {
        vr_error ignored;
        if (!vr_json_parse(sw_json, strlen(sw_json), VR_YOUTUBE_HOME_RESPONSE_LIMIT,
                           &document, &ignored)) {
            free(sw_json);
            return;
        }
    }
    free(sw_json);
    root = vr_json_root_value(document);
    ytcfg = path_value(document, root, "/0/2");
    device = vr_json_array_get_value(
        document, vr_json_array_get_value(document, ytcfg, 0U), 0U);
    if (value_string(document, vr_json_array_get_value(document, ytcfg, 1U),
                     &value, &length)) {
        copy_default(session->api_key, sizeof(session->api_key), value, length,
                     vr_youtube_api_key);
    }
#define COPY_DEVICE_FIELD(index_value, field, default_value) do { \
    const char *field_text_ = NULL; \
    size_t field_length_ = 0U; \
    if (value_string(document, vr_json_array_get_value(document, device, (index_value)), \
                     &field_text_, &field_length_)) \
        copy_default(session->field, sizeof(session->field), field_text_, field_length_, \
                     (default_value)); \
} while (0)
    COPY_DEVICE_FIELD(16U, client_version, vr_youtube_client_version);
    COPY_DEVICE_FIELD(17U, os_name, "Windows");
    COPY_DEVICE_FIELD(18U, os_version, "10.0");
    COPY_DEVICE_FIELD(86U, browser_name, "Chrome");
    COPY_DEVICE_FIELD(87U, browser_version, "125.0.0.0");
    COPY_DEVICE_FIELD(11U, device_make, "");
    COPY_DEVICE_FIELD(12U, device_model, "");
    COPY_DEVICE_FIELD(79U, timezone, "UTC");
#undef COPY_DEVICE_FIELD
    if (value_string(document, vr_json_array_get_value(document, device, 13U),
                     &value, &length)) {
        copy_default(session->visitor, sizeof(session->visitor), value, length, "visitor");
    }
    vr_json_document_free(document);
}

static bool build_context(const vr_home_session *session, vr_home_buffer *output) {
#define APPEND_FIELD(name, value, comma) do { \
    if (((comma) && !append_text(output, ",")) || \
        !append_json_string(output, (name)) || !append_text(output, ":") || \
        !append_json_string(output, (value))) return false; \
} while (0)
    if (!append_text(output, "{\"client\":{")) return false;
    APPEND_FIELD("hl", "en", false);
    APPEND_FIELD("gl", "US", true);
    APPEND_FIELD("clientName", "WEB", true);
    APPEND_FIELD("clientVersion", session->client_version, true);
    APPEND_FIELD("visitorData", session->visitor, true);
    APPEND_FIELD("userAgent", vr_youtube_user_agent, true);
    APPEND_FIELD("osName", session->os_name, true);
    APPEND_FIELD("osVersion", session->os_version, true);
    APPEND_FIELD("browserName", session->browser_name, true);
    APPEND_FIELD("browserVersion", session->browser_version, true);
    APPEND_FIELD("deviceMake", session->device_make, true);
    APPEND_FIELD("deviceModel", session->device_model, true);
    APPEND_FIELD("timeZone", session->timezone, true);
    if (!append_text(output,
        ",\"remoteHost\":\"\",\"screenDensityFloat\":1,\"screenHeightPoints\":1440,"
        "\"screenPixelDensity\":1,\"screenWidthPoints\":2560,\"platform\":\"DESKTOP\","
        "\"clientFormFactor\":\"UNKNOWN_FORM_FACTOR\","
        "\"userInterfaceTheme\":\"USER_INTERFACE_THEME_LIGHT\","
        "\"utcOffsetMinutes\":0,\"memoryTotalKbytes\":\"8000000\","
        "\"originalUrl\":\"https://www.youtube.com/\","
        "\"mainAppWebInfo\":{\"graftUrl\":\"https://www.youtube.com/\","
        "\"pwaInstallabilityStatus\":\"PWA_INSTALLABILITY_STATUS_UNKNOWN\","
        "\"webDisplayMode\":\"WEB_DISPLAY_MODE_BROWSER\","
        "\"isWebNativeShareAvailable\":true}},"
        "\"user\":{\"enableSafetyMode\":false,\"lockedSafetyMode\":false},"
        "\"request\":{\"useSsl\":true,\"internalExperimentFlags\":[]}}")) return false;
#undef APPEND_FIELD
    return true;
}

static bool parse_colon_duration(const char *text, size_t length, uint64_t *seconds) {
    uint64_t result = 0U;
    size_t parts = 0U;
    size_t cursor = 0U;
    while (cursor < length) {
        size_t start = cursor;
        uint64_t part = 0U;
        while (cursor < length && text[cursor] != ':') {
            unsigned char byte = (unsigned char)text[cursor++];
            if (byte < (unsigned char)'0' || byte > (unsigned char)'9') return false;
            if (part > (UINT64_MAX - (uint64_t)(byte - (unsigned char)'0')) / 10U)
                return false;
            part = part * 10U + (uint64_t)(byte - (unsigned char)'0');
        }
        if (cursor == start) return false;
        if (result > (UINT64_MAX - part) / 60U) return false;
        result = result * 60U + part;
        ++parts;
        if (cursor < length) ++cursor;
    }
    if (parts < 2U || parts > 3U || result == 0U || result > 7U * 24U * 3600U)
        return false;
    *seconds = result;
    return true;
}

static bool trimmed_text(const char *text, size_t length, size_t *start, size_t *end) {
    *start = 0U;
    *end = length;
    while (*start < *end && isspace((unsigned char)text[*start])) ++*start;
    while (*end > *start && isspace((unsigned char)text[*end - 1U])) --*end;
    return true;
}

static bool node_text(const vr_json_document *document, vr_json_value node,
                      char **text) {
    const char *raw = NULL;
    size_t raw_length = 0U;
    size_t start;
    size_t end;
    vr_home_buffer output = {0};
    vr_json_value runs;
    size_t index;
    *text = NULL;
    if (value_string(document, node, &raw, &raw_length)) {
        (void)trimmed_text(raw, raw_length, &start, &end);
        *text = strndup(raw + start, end - start);
        return *text != NULL;
    }
    if (string_path(document, node, "/simpleText", &raw, &raw_length) ||
        string_path(document, node, "/content", &raw, &raw_length)) {
        (void)trimmed_text(raw, raw_length, &start, &end);
        *text = strndup(raw + start, end - start);
        return *text != NULL;
    }
    runs = vr_json_object_get_value(document, node, "runs");
    if (!vr_json_value_is_array(document, runs)) {
        *text = strdup("");
        return *text != NULL;
    }
    for (index = 0U; index < vr_json_value_size(document, runs); ++index) {
        vr_json_value run = vr_json_array_get_value(document, runs, index);
        if (value_string(document, vr_json_object_get_value(document, run, "text"),
                         &raw, &raw_length) && !append_bytes(&output, raw, raw_length)) {
            buffer_clear(&output);
            return false;
        }
    }
    (void)trimmed_text(output.data == NULL ? "" : output.data, output.length,
                       &start, &end);
    *text = strndup(output.data == NULL ? "" : output.data + start, end - start);
    buffer_clear(&output);
    return *text != NULL;
}

static bool node_duration(const vr_json_document *document, vr_json_value node,
                          uint64_t *duration) {
    static const char *const fields[] = {"lengthText", "thumbnailText", "durationText"};
    size_t index;
    for (index = 0U; index < sizeof(fields) / sizeof(fields[0]); ++index) {
        char *text = NULL;
        if (node_text(document, vr_json_object_get_value(document, node, fields[index]),
                      &text)) {
            const bool parsed = parse_colon_duration(text, strlen(text), duration);
            free(text);
            if (parsed) return true;
        }
    }
    {
        static const char *const paths[] = {
            "/contentImage/thumbnailViewModel/overlays",
            "/contentImage/collectionThumbnailViewModel/primaryThumbnail/thumbnailViewModel/overlays"
        };
        size_t path_index;
        for (path_index = 0U; path_index < sizeof(paths) / sizeof(paths[0]); ++path_index) {
            vr_json_value overlays = path_value(document, node, paths[path_index]);
            size_t overlay_index;
            if (!vr_json_value_is_array(document, overlays)) continue;
            for (overlay_index = 0U;
                 overlay_index < vr_json_value_size(document, overlays); ++overlay_index) {
                vr_json_value overlay = vr_json_array_get_value(document, overlays, overlay_index);
                char *text = NULL;
                if (node_text(document,
                        path_value(document, overlay,
                            "/thumbnailOverlayTimeStatusRenderer/text"), &text)) {
                    const bool parsed = parse_colon_duration(text, strlen(text), duration);
                    free(text);
                    if (parsed) return true;
                }
            }
        }
    }
    {
        vr_json_value overlays = vr_json_object_get_value(document, node, "thumbnailOverlays");
        size_t overlay_index;
        if (vr_json_value_is_array(document, overlays)) {
            for (overlay_index = 0U;
                 overlay_index < vr_json_value_size(document, overlays); ++overlay_index) {
                vr_json_value overlay = vr_json_array_get_value(document, overlays, overlay_index);
                char *text = NULL;
                if (node_text(document,
                        path_value(document, overlay,
                            "/thumbnailOverlayTimeStatusRenderer/text"), &text)) {
                    const bool parsed = parse_colon_duration(text, strlen(text), duration);
                    free(text);
                    if (parsed) return true;
                }
            }
        }
    }
    return false;
}

static bool node_is_short(const vr_json_document *document, vr_json_value node,
                          const char *renderer) {
    static const char *const paths[] = {
        "/navigationEndpoint/reelWatchEndpoint/videoId",
        "/onTap/innertubeCommand/reelWatchEndpoint/videoId",
        "/rendererContext/commandContext/onTap/innertubeCommand/reelWatchEndpoint/videoId"
    };
    size_t index;
    vr_json_value url;
    vr_json_value overlays;
    if (strcmp(renderer, "shortsLockupViewModel") == 0 ||
        strcmp(renderer, "reelItemRenderer") == 0) return true;
    for (index = 0U; index < sizeof(paths) / sizeof(paths[0]); ++index) {
        if (path_value(document, node, paths[index]) != NULL) return true;
    }
    url = path_value(document, node,
                     "/navigationEndpoint/commandMetadata/webCommandMetadata/url");
    {
        const char *text = NULL;
        size_t length = 0U;
        if (value_string(document, url, &text, &length) &&
            strstr(text, "/shorts/") != NULL) return true;
    }
    overlays = vr_json_object_get_value(document, node, "thumbnailOverlays");
    if (vr_json_value_is_array(document, overlays)) {
        for (index = 0U; index < vr_json_value_size(document, overlays); ++index) {
            vr_json_value overlay = vr_json_array_get_value(document, overlays, index);
            const char *style = NULL;
            size_t length = 0U;
            if (string_path(document, overlay,
                    "/thumbnailOverlayTimeStatusRenderer/style", &style, &length) &&
                length == sizeof("SHORTS") - 1U && memcmp(style, "SHORTS", length) == 0)
                return true;
        }
    }
    return false;
}

static bool renderer_is_video(const char *renderer) {
    static const char *const allowed[] = {
        "videoRenderer", "gridVideoRenderer", "richItemRenderer",
        "compactVideoRenderer", "lockupViewModel", "shortsLockupViewModel",
        "reelItemRenderer"
    };
    size_t index;
    for (index = 0U; index < sizeof(allowed) / sizeof(allowed[0]); ++index)
        if (strcmp(renderer, allowed[index]) == 0) return true;
    return false;
}

static bool valid_video_id(const char *id, size_t length) {
    size_t index;
    if (length != 11U) return false;
    for (index = 0U; index < length; ++index) {
        unsigned char byte = (unsigned char)id[index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'-' || byte == (unsigned char)'_')) return false;
    }
    return true;
}

static bool parse_video(const vr_json_document *document, vr_json_value node,
                        const char *renderer, vr_youtube_home_video *video) {
    static const char *const title_paths[] = {
        "/title", "/metadata/lockupMetadataViewModel/title",
        "/overlayMetadata/primaryText", "/headline"
    };
    const char *id = NULL;
    size_t id_length = 0U;
    size_t index;
    vr_json_value content_type;
    const char *content_type_text = NULL;
    size_t content_type_length = 0U;
    memset(video, 0, sizeof(*video));
    if (!renderer_is_video(renderer) ||
        vr_json_object_get_value(document, node, "playlistId") != NULL) return false;
    if (strcmp(renderer, "lockupViewModel") == 0) {
        content_type = vr_json_object_get_value(document, node, "contentType");
        if (value_string(document, content_type, &content_type_text, &content_type_length) &&
            (content_type_length != sizeof("LOCKUP_CONTENT_TYPE_VIDEO") - 1U ||
             memcmp(content_type_text, "LOCKUP_CONTENT_TYPE_VIDEO", content_type_length) != 0))
            return false;
        if (!value_string(document, vr_json_object_get_value(document, node, "contentId"),
                          &id, &id_length)) {
            (void)string_path(document, node,
                "/rendererContext/commandContext/onTap/innertubeCommand/watchEndpoint/videoId",
                &id, &id_length);
        }
    } else if (strcmp(renderer, "shortsLockupViewModel") == 0) {
        if (!string_path(document, node, "/onTap/innertubeCommand/reelWatchEndpoint/videoId",
                         &id, &id_length))
            (void)string_path(document, node, "/navigationEndpoint/reelWatchEndpoint/videoId",
                             &id, &id_length);
    } else if (!value_string(document, vr_json_object_get_value(document, node, "videoId"),
                             &id, &id_length) &&
               !string_path(document, node, "/navigationEndpoint/watchEndpoint/videoId",
                            &id, &id_length) &&
               !string_path(document, node, "/onTap/innertubeCommand/watchEndpoint/videoId",
                            &id, &id_length)) {
        return false;
    }
    if (!valid_video_id(id, id_length)) return false;
    memcpy(video->id, id, id_length);
    video->id[id_length] = '\0';
    video->title = strdup("");
    video->renderer = strdup(renderer);
    if (video->title == NULL || video->renderer == NULL) goto allocation_error;
    for (index = 0U; index < sizeof(title_paths) / sizeof(title_paths[0]); ++index) {
        char *title = NULL;
        if (node_text(document, path_value(document, node, title_paths[index]), &title) &&
            title != NULL && title[0] != '\0') {
            free(video->title);
            video->title = title;
            break;
        }
        free(title);
    }
    if (video->title[0] == '\0' &&
        vr_json_object_get_value(document, node, "thumbnail") == NULL &&
        vr_json_object_get_value(document, node, "contentImage") == NULL) {
        free(video->title);
        free(video->renderer);
        memset(video, 0, sizeof(*video));
        return false;
    }
    video->is_short = node_is_short(document, node, renderer);
    video->has_duration = node_duration(document, node, &video->duration_seconds);
    return true;

allocation_error:
    free(video->title);
    free(video->renderer);
    memset(video, 0, sizeof(*video));
    return false;
}

static bool add_video(const vr_json_document *document, vr_json_value node,
                      const char *renderer, vr_youtube_home_video *videos,
                      size_t *count, size_t capacity, size_t depth) {
    vr_youtube_home_video parsed;
    size_t index;
    if (*count >= capacity || depth > VR_YOUTUBE_HOME_MAX_DEPTH) return true;
    if (parse_video(document, node, renderer, &parsed)) {
        bool duplicate = false;
        for (index = 0U; index < *count; ++index) {
            if (strcmp(videos[index].id, parsed.id) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            free(parsed.title);
            free(parsed.renderer);
        } else {
            videos[(*count)++] = parsed;
            if (*count >= capacity) return true;
        }
    }
    if (vr_json_value_is_object(document, node)) {
        size_t entries = vr_json_value_size(document, node);
        for (index = 0U; index < entries; ++index) {
            const char *key = NULL;
            size_t key_length = 0U;
            vr_json_value child = NULL;
            char *child_renderer;
            bool ok;
            if (!vr_json_object_entry_at(document, node, index, &key, &key_length, &child))
                continue;
            child_renderer = strndup(key, key_length);
            if (child_renderer == NULL) return false;
            ok = add_video(document, child, child_renderer, videos, count, capacity, depth + 1U);
            free(child_renderer);
            if (!ok || *count >= capacity) return ok;
        }
    } else if (vr_json_value_is_array(document, node)) {
        for (index = 0U; index < vr_json_value_size(document, node); ++index) {
            if (!add_video(document, vr_json_array_get_value(document, node, index),
                           renderer, videos, count, capacity, depth + 1U)) return false;
            if (*count >= capacity) return true;
        }
    }
    return true;
}

static bool append_token(const char *token, size_t length, char **tokens,
                         size_t *count, size_t capacity) {
    size_t index;
    if (length == 0U || length > 4096U || *count >= capacity) return true;
    for (index = 0U; index < *count; ++index) {
        if (strlen(tokens[index]) == length && memcmp(tokens[index], token, length) == 0)
            return true;
    }
    tokens[*count] = strndup(token, length);
    if (tokens[*count] == NULL) return false;
    ++*count;
    return true;
}

static bool collect_tokens(const vr_json_document *document, vr_json_value node,
                           char **tokens, size_t *count, size_t depth) {
    size_t index;
    if (depth > VR_YOUTUBE_HOME_MAX_DEPTH || *count >= VR_YOUTUBE_HOME_MAX_TOKENS) return true;
    if (vr_json_value_is_object(document, node)) {
        size_t entries = vr_json_value_size(document, node);
        for (index = 0U; index < entries; ++index) {
            const char *key = NULL;
            size_t key_length = 0U;
            vr_json_value child = NULL;
            bool continuation_key;
            if (!vr_json_object_entry_at(document, node, index, &key, &key_length, &child))
                continue;
            continuation_key = (key_length == sizeof("continuationCommand") - 1U &&
                                 memcmp(key, "continuationCommand", key_length) == 0) ||
                               (key_length == sizeof("nextContinuationData") - 1U &&
                                memcmp(key, "nextContinuationData", key_length) == 0) ||
                               (key_length == sizeof("reloadContinuationData") - 1U &&
                                memcmp(key, "reloadContinuationData", key_length) == 0);
            if (continuation_key && vr_json_value_is_object(document, child)) {
                vr_json_value token_value = vr_json_object_get_value(document, child, "token");
                const char *token = NULL;
                size_t token_length = 0U;
                if (token_value == NULL)
                    token_value = vr_json_object_get_value(document, child, "continuation");
                if (value_string(document, token_value, &token, &token_length) &&
                    !append_token(token, token_length, tokens, count,
                                  VR_YOUTUBE_HOME_MAX_TOKENS)) return false;
            }
            if (!collect_tokens(document, child, tokens, count, depth + 1U)) return false;
            if (*count >= VR_YOUTUBE_HOME_MAX_TOKENS) return true;
        }
    } else if (vr_json_value_is_array(document, node)) {
        for (index = 0U; index < vr_json_value_size(document, node); ++index) {
            if (!collect_tokens(document, vr_json_array_get_value(document, node, index),
                                tokens, count, depth + 1U)) return false;
            if (*count >= VR_YOUTUBE_HOME_MAX_TOKENS) return true;
        }
    }
    return true;
}

static bool add_log(vr_youtube_home_stats *stats, const char *line) {
    char **resized;
    char *copy;
    if (stats->log_line_count >= 40U) return true;
    copy = strdup(line);
    if (copy == NULL) return false;
    resized = realloc(stats->log_lines,
                      (stats->log_line_count + 1U) * sizeof(*stats->log_lines));
    if (resized == NULL) {
        free(copy);
        return false;
    }
    stats->log_lines = resized;
    stats->log_lines[stats->log_line_count++] = copy;
    return true;
}

static size_t utf8_prefix(const char *text, size_t length, size_t characters) {
    size_t cursor = 0U;
    size_t count = 0U;
    while (cursor < length && count < characters) {
        unsigned char byte = (unsigned char)text[cursor];
        size_t width = byte < 0x80U ? 1U :
                       (byte >= 0xC2U && byte <= 0xDFU) ? 2U :
                       (byte >= 0xE0U && byte <= 0xEFU) ? 3U :
                       (byte >= 0xF0U && byte <= 0xF4U) ? 4U : 1U;
        if (width > length - cursor) width = 1U;
        cursor += width;
        ++count;
    }
    return cursor;
}

static void duration_text(const vr_youtube_home_video *video,
                          char output[32]) {
    if (!video->has_duration) {
        (void)snprintf(output, 32U, "-");
    } else if (video->duration_seconds >= 3600U) {
        (void)snprintf(output, 32U, "%" PRIu64 ":%02" PRIu64 ":%02" PRIu64,
                       video->duration_seconds / 3600U,
                       (video->duration_seconds / 60U) % 60U,
                       video->duration_seconds % 60U);
    } else {
        (void)snprintf(output, 32U, "%" PRIu64 ":%02" PRIu64,
                       video->duration_seconds / 60U, video->duration_seconds % 60U);
    }
}

static size_t eligible_count(const vr_youtube_home_video *videos, size_t count,
                             bool long_only, uint64_t minimum) {
    size_t eligible = 0U;
    size_t index;
    for (index = 0U; index < count; ++index) {
        if (!long_only || (!videos[index].is_short &&
            (!videos[index].has_duration || videos[index].duration_seconds >= minimum)))
            ++eligible;
    }
    return eligible;
}

static bool filter_videos(vr_youtube_home_video *videos, size_t count,
                          size_t requested, bool long_only, uint64_t minimum,
                          vr_youtube_home_feed *feed) {
    size_t index;
    size_t kept = 0U;
    size_t eligible = 0U;
    memset(&feed->stats, 0, sizeof(feed->stats));
    feed->stats.candidate_count = count;
    feed->stats.min_duration_seconds = minimum;
    for (index = 0U; index < count; ++index) {
        vr_youtube_home_video *video = &videos[index];
        const char *decision = NULL;
        char duration[32];
        char title[320];
        size_t title_length;
        char log[768];
        if (video->is_short) ++feed->stats.explicit_shorts_count;
        if (!long_only || !video->is_short) {
            if (video->has_duration) ++feed->stats.known_duration_count;
            else ++feed->stats.unknown_duration_count;
        }
        if (long_only) {
            bool keep;
            if (video->is_short) {
                decision = "short";
                keep = false;
            } else if (video->has_duration && video->duration_seconds < minimum) {
                ++feed->stats.below_min_duration_count;
                decision = "below_min_duration";
                keep = false;
            } else {
                if (!video->has_duration) ++feed->stats.kept_unknown_duration_count;
                decision = video->has_duration ? "keep" : "keep_unknown_duration";
                ++eligible;
                keep = true;
            }
            if (feed->stats.log_line_count < 20U) {
                size_t cursor;
                duration_text(video, duration);
                title_length = utf8_prefix(video->title, strlen(video->title), 72U);
                if (title_length >= sizeof(title)) title_length = sizeof(title) - 1U;
                memcpy(title, video->title, title_length);
                title[title_length] = '\0';
                for (cursor = 0U; cursor < title_length; ++cursor)
                    if (title[cursor] == '\n') title[cursor] = ' ';
                (void)snprintf(log, sizeof(log), "[%s] %s dur=%s type=%s :: %s",
                               (strcmp(decision, "keep") == 0 ||
                                strcmp(decision, "keep_unknown_duration") == 0) ? "keep" : "skip",
                               video->id, duration, video->renderer, title);
                if (!add_log(&feed->stats, log)) return false;
            }
            if (!keep) {
                free(video->title);
                free(video->renderer);
                video->title = NULL;
                video->renderer = NULL;
            } else if (kept < requested) {
                if (kept != index) {
                    videos[kept] = videos[index];
                    memset(&videos[index], 0, sizeof(videos[index]));
                }
                ++kept;
            } else {
                free(video->title);
                free(video->renderer);
                video->title = NULL;
                video->renderer = NULL;
            }
        } else {
            ++eligible;
            if (kept < requested) {
                if (kept != index) {
                    videos[kept] = videos[index];
                    memset(&videos[index], 0, sizeof(videos[index]));
                }
                ++kept;
            } else {
                free(video->title);
                free(video->renderer);
                video->title = NULL;
                video->renderer = NULL;
            }
        }
    }
    feed->stats.eligible_count = eligible;
    if (!long_only) {
        char log[192];
        (void)snprintf(log, sizeof(log),
                       "raw_candidates=%zu candidate_limit=%zu requested=%zu",
                       count, requested, requested);
        if (!add_log(&feed->stats, log)) return false;
        (void)snprintf(log, sizeof(log),
                       "explicit_shorts=%zu known_duration=%zu unknown_duration=%zu",
                       feed->stats.explicit_shorts_count,
                       feed->stats.known_duration_count,
                       feed->stats.unknown_duration_count);
        if (!add_log(&feed->stats, log)) return false;
        (void)snprintf(log, sizeof(log), "eligible=%zu returned=%zu",
                       eligible, eligible < requested ? eligible : requested);
        if (!add_log(&feed->stats, log)) return false;
    }
    feed->videos = videos;
    feed->video_count = kept;
    return true;
}

static char *cookie_auth(const char *cookies) {
    static const char *const names[] = {"SAPISID", "__Secure-3PAPISID", "APISID"};
    const char *secret = NULL;
    uint64_t timestamp;
    char source[2048];
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_length = 0U;
    char output[128];
    size_t index;
    time_t now;
    int length;
    for (index = 0U; index < sizeof(names) / sizeof(names[0]); ++index) {
        secret = cookie_lookup(cookies, names[index]);
        if (secret != NULL) break;
    }
    if (secret == NULL) return NULL;
    {
        const char *end = strchr(secret, ';');
        size_t secret_length = end == NULL ? strlen(secret) : (size_t)(end - secret);
        if (secret_length >= sizeof(source) - 64U) return NULL;
        now = time(NULL);
        if (now < 0) return NULL;
        timestamp = (uint64_t)now;
        length = snprintf(source, sizeof(source), "%" PRIu64 " %.*s %s",
                          timestamp, (int)secret_length, secret, vr_youtube_origin);
    }
    if (length < 0 || (size_t)length >= sizeof(source) ||
        EVP_Digest(source, (size_t)length, digest, &digest_length,
                   EVP_sha1(), NULL) != 1 || digest_length != 20U) return NULL;
    length = snprintf(output, sizeof(output),
                      "SAPISIDHASH %" PRIu64 "_", timestamp);
    if (length < 0 || (size_t)length + 40U >= sizeof(output)) return NULL;
    for (index = 0U; index < digest_length; ++index)
        (void)snprintf(output + (size_t)length + index * 2U, 3U, "%02x", digest[index]);
    return strdup(output);
}

static bool make_sw_cookie(const char *timezone, const char *cookies,
                           char **header) {
    const char *visitor = cookie_lookup(cookies, "VISITOR_INFO1_LIVE");
    const char *visitor_end;
    size_t visitor_length;
    vr_home_buffer result = {0};
    size_t index;
    *header = NULL;
    if (visitor == NULL) visitor = "visitor";
    visitor_end = strchr(visitor, ';');
    visitor_length = visitor_end == NULL ? strlen(visitor) : (size_t)(visitor_end - visitor);
    for (index = 0U; timezone[index] != '\0'; ++index) {
        unsigned char byte = (unsigned char)timezone[index];
        if (byte < 0x20U || byte == 0x7FU) return true;
    }
    if (!append_text(&result, "PREF=tz=")) {
        buffer_clear(&result);
        return false;
    }
    for (index = 0U; timezone[index] != '\0'; ++index) {
        char byte = timezone[index] == '/' ? '.' : timezone[index];
        if (!append_bytes(&result, &byte, 1U)) {
            buffer_clear(&result);
            return false;
        }
    }
    if (!append_text(&result, ";VISITOR_INFO1_LIVE=") ||
        !append_bytes(&result, visitor, visitor_length) || !append_text(&result, ";")) {
        buffer_clear(&result);
        return false;
    }
    *header = result.data;
    return true;
}

static bool build_browse_body(const vr_home_session *session, const char *continuation,
                              char **body, size_t *body_length) {
    vr_home_buffer result = {0};
    *body = NULL;
    *body_length = 0U;
    if (!append_text(&result, "{\"context\":")) goto failure;
    {
        vr_home_buffer context = {0};
        if (!build_context(session, &context) ||
            !append_bytes(&result, context.data, context.length)) {
            buffer_clear(&context);
            goto failure;
        }
        buffer_clear(&context);
    }
    if (continuation == NULL) {
        if (!append_text(&result, ",\"browseId\":\"FEwhat_to_watch\"}")) goto failure;
    } else if (!append_text(&result, ",\"continuation\":") ||
               !append_json_string(&result, continuation) ||
               !append_text(&result, "}")) {
        goto failure;
    }
    *body = result.data;
    *body_length = result.length;
    return true;

failure:
    buffer_clear(&result);
    return false;
}

static bool append_page_videos(const vr_json_document *document,
                               vr_youtube_home_video *all, size_t *all_count,
                               size_t page_limit, size_t all_capacity) {
    vr_youtube_home_video *page;
    size_t page_count = 0U;
    size_t index;
    page = calloc(page_limit == 0U ? 1U : page_limit, sizeof(*page));
    if (page == NULL) return false;
    if (!add_video(document, vr_json_root_value(document), "", page,
                   &page_count, page_limit, 0U)) {
        free(page);
        return false;
    }
    for (index = 0U; index < page_count && *all_count < all_capacity; ++index) {
        size_t prior;
        bool duplicate = false;
        for (prior = 0U; prior < *all_count; ++prior) {
            if (strcmp(all[prior].id, page[index].id) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            free(page[index].title);
            free(page[index].renderer);
        } else {
            all[(*all_count)++] = page[index];
        }
    }
    for (; index < page_count; ++index) {
        free(page[index].title);
        free(page[index].renderer);
    }
    free(page);
    return true;
}

bool vr_youtube_home_feed_fetch(const char *cookies_text, const char *proxy,
                                size_t limit, bool long_videos_only,
                                uint64_t min_duration_seconds,
                                vr_youtube_home_feed *feed, vr_error *error) {
    char *cookies = NULL;
    char *base = NULL;
    char *sw_url = NULL;
    char *sw_cookie = NULL;
    char *browse_base = NULL;
    char *escaped_key = NULL;
    char *authorization = NULL;
    char *sw_text = NULL;
    char *all_tokens[VR_YOUTUBE_HOME_MAX_TOKENS] = {0};
    char *queue[VR_YOUTUBE_HOME_MAX_TOKENS] = {0};
    char *visited[VR_YOUTUBE_HOME_MAX_TOKENS] = {0};
    size_t token_count = 0U;
    size_t queue_count = 0U;
    size_t visited_count = 0U;
    size_t queue_cursor = 0U;
    size_t all_count = 0U;
    size_t candidates;
    size_t candidate_capacity;
    size_t page;
    vr_youtube_home_video *all = NULL;
    vr_home_session session;
    bool succeeded = false;
    const char *effective_proxy = proxy == NULL || proxy[0] == '\0' ? NULL : proxy;
    if (feed == NULL || cookies_text == NULL || limit == 0U || limit > 100U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube Home feed request");
        return false;
    }
    memset(feed, 0, sizeof(*feed));
    vr_error_clear(error);
    if (!cookie_header(cookies_text, &cookies, error) || !home_base(&base, error)) goto done;
    candidates = long_videos_only ? (limit * 8U > 400U ? 400U : (limit * 8U < 80U ? 80U : limit * 8U)) : limit;
    candidate_capacity = long_videos_only ? candidates * 4U : candidates;
    all = calloc(candidate_capacity, sizeof(*all));
    if (all == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube Home candidates");
        goto done;
    }
    sw_url = joined_url(base, "/sw.js_data");
    browse_base = joined_url(base, "/youtubei/v1/browse?key=");
    if (sw_url == NULL || browse_base == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube Home URL");
        goto done;
    }
    {
        const char *timezone_env = getenv("TZ");
        const char *timezone = timezone_env == NULL ? "UTC" : timezone_env;
        vr_home_buffer ignored_body = {0};
        const char *headers[2];
        size_t header_count = 0U;
        long status = 0L;
        char referer[160];
        (void)snprintf(referer, sizeof(referer), "Referer: %s/sw.js", vr_youtube_origin);
        headers[header_count++] = referer;
        if (!make_sw_cookie(timezone, cookies, &sw_cookie)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube session cookie");
            buffer_clear(&ignored_body);
            goto done;
        }
        if (sw_cookie != NULL) {
            char *cookie_line = malloc(strlen(sw_cookie) + sizeof("Cookie: "));
            if (cookie_line == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube session header");
                buffer_clear(&ignored_body);
                goto done;
            }
            (void)snprintf(cookie_line, strlen(sw_cookie) + sizeof("Cookie: "),
                           "Cookie: %s", sw_cookie);
            headers[header_count++] = cookie_line;
            ignored_body.maximum = VR_YOUTUBE_HOME_RESPONSE_LIMIT;
            {
                vr_error ignored_error;
                if (http_request(sw_url, effective_proxy, false, NULL, 0U,
                                 headers, header_count, &ignored_body, &status,
                                 &ignored_error) && status >= 200L && status < 300L) {
                    sw_text = ignored_body.data;
                    ignored_body.data = NULL;
                }
            }
            free(cookie_line);
        }
        buffer_clear(&ignored_body);
    }
    if (sw_text == NULL) sw_text = strdup("");
    if (sw_text == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube session response");
        goto done;
    }
    {
        const char *timezone_env = getenv("TZ");
        session_from_sw(sw_text, cookies,
                        timezone_env == NULL ? "UTC" : timezone_env, &session);
    }
    {
        CURL *escape_handle = curl_easy_init();
        vr_home_buffer url = {0};
        char *old = browse_base;
        if (escape_handle == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to create YouTube URL encoder");
            goto done;
        }
        escaped_key = curl_easy_escape(escape_handle, session.api_key, 0);
        curl_easy_cleanup(escape_handle);
        if (escaped_key == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to encode YouTube API key");
            goto done;
        }
        browse_base = NULL;
        if (!append_text(&url, old) || !append_text(&url, escaped_key) ||
            !append_text(&url, "&prettyPrint=false")) {
            free(old);
            buffer_clear(&url);
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube browse URL");
            goto done;
        }
        free(old);
        browse_base = url.data;
    }
    authorization = cookie_auth(cookies);
    for (page = 0U; page < 4U; ++page) {
        vr_home_buffer response_body = {0};
        vr_json_document *payload = NULL;
        char *request_body = NULL;
        size_t request_body_length = 0U;
        const char *headers[10];
        size_t header_count = 0U;
        char *cookie_line = NULL;
        char *client_name = NULL;
        char *client_version = NULL;
        char *visitor_line = NULL;
        long status = 0L;
        char *request_url = browse_base;
        const char *continuation = NULL;
        size_t continuation_length = 0U;
        size_t token_index;
        if (page != 0U) {
            if (queue_cursor >= queue_count) break;
            continuation = queue[queue_cursor++];
            continuation_length = strlen(continuation);
            (void)continuation_length;
        }
        if (!build_browse_body(&session, continuation, &request_body,
                               &request_body_length)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube browse request");
            goto page_done;
        }
        cookie_line = malloc(strlen(cookies) + sizeof("Cookie: "));
        client_name = strdup("X-YouTube-Client-Name: 1");
        {
            size_t length = strlen(session.client_version) +
                            sizeof("X-YouTube-Client-Version: ");
            client_version = malloc(length);
            if (client_version != NULL)
                (void)snprintf(client_version, length,
                               "X-YouTube-Client-Version: %s", session.client_version);
        }
        {
            size_t length = strlen(session.visitor) + sizeof("X-Goog-Visitor-Id: ");
            visitor_line = malloc(length);
            if (visitor_line != NULL)
                (void)snprintf(visitor_line, length, "X-Goog-Visitor-Id: %s", session.visitor);
        }
        if (cookie_line == NULL || client_name == NULL || client_version == NULL ||
            visitor_line == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube request headers");
            goto page_done;
        }
        (void)snprintf(cookie_line, strlen(cookies) + sizeof("Cookie: "), "Cookie: %s", cookies);
        headers[header_count++] = "Origin: https://www.youtube.com";
        headers[header_count++] = "Referer: https://www.youtube.com/";
        headers[header_count++] = cookie_line;
        headers[header_count++] = client_name;
        headers[header_count++] = client_version;
        headers[header_count++] = visitor_line;
        headers[header_count++] = "Content-Type: application/json";
        if (authorization != NULL) {
            char *authorization_line = malloc(strlen(authorization) + sizeof("Authorization: "));
            if (authorization_line == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube auth header");
                goto page_done;
            }
            (void)snprintf(authorization_line, strlen(authorization) + sizeof("Authorization: "),
                           "Authorization: %s", authorization);
            headers[header_count++] = authorization_line;
            headers[header_count++] = "X-Goog-Authuser: 0";
        }
        response_body.maximum = VR_YOUTUBE_HOME_RESPONSE_LIMIT;
        if (!http_request(request_url, effective_proxy, true,
                          request_body, request_body_length,
                          headers, header_count, &response_body, &status, error)) {
            if (authorization != NULL) free((char *)headers[header_count - 2U]);
            goto page_done;
        }
        if (status < 200L || status >= 300L) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE,
                         "youtube home browse HTTP %ld", status);
            if (authorization != NULL) free((char *)headers[header_count - 2U]);
            goto page_done;
        }
        if (!vr_json_parse(response_body.data, response_body.length,
                           VR_YOUTUBE_HOME_RESPONSE_LIMIT, &payload, error)) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "invalid YouTube browse JSON");
            if (authorization != NULL) free((char *)headers[header_count - 2U]);
            goto page_done;
        }
        if (!append_page_videos(payload, all, &all_count, candidates,
                                candidate_capacity) ||
            !collect_tokens(payload, vr_json_root_value(payload), all_tokens,
                            &token_count, 0U)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube browse response");
            if (authorization != NULL) free((char *)headers[header_count - 2U]);
            goto page_done;
        }
        for (token_index = 0U; token_index < token_count &&
             queue_count < VR_YOUTUBE_HOME_MAX_TOKENS; ++token_index) {
            size_t seen;
            bool duplicate = false;
            for (seen = 0U; seen < visited_count; ++seen)
                if (strcmp(visited[seen], all_tokens[token_index]) == 0) duplicate = true;
            if (!duplicate && visited_count < VR_YOUTUBE_HOME_MAX_TOKENS) {
                visited[visited_count++] = strdup(all_tokens[token_index]);
                queue[queue_count++] = strdup(all_tokens[token_index]);
                if (visited[visited_count - 1U] == NULL || queue[queue_count - 1U] == NULL) {
                    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to queue YouTube continuation");
                    if (authorization != NULL) free((char *)headers[header_count - 2U]);
                    goto page_done;
                }
            }
            free(all_tokens[token_index]);
            all_tokens[token_index] = NULL;
        }
        token_count = 0U;
        if (authorization != NULL) free((char *)headers[header_count - 2U]);
        if ((!long_videos_only && all_count >= limit) ||
            (long_videos_only && all_count >= candidates &&
             eligible_count(all, all_count, true, min_duration_seconds) >= limit)) {
            vr_json_document_free(payload);
            payload = NULL;
            free(request_body);
            free(cookie_line);
            free(client_name);
            free(client_version);
            free(visitor_line);
            buffer_clear(&response_body);
            break;
        }
        vr_json_document_free(payload);
        payload = NULL;
        free(request_body);
        free(cookie_line);
        free(client_name);
        free(client_version);
        free(visitor_line);
        buffer_clear(&response_body);
        continue;

page_done:
        vr_json_document_free(payload);
        free(request_body);
        free(cookie_line);
        free(client_name);
        free(client_version);
        free(visitor_line);
        buffer_clear(&response_body);
        goto done;
    }
    if (!filter_videos(all, all_count, limit, long_videos_only,
                       min_duration_seconds, feed)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build YouTube Home scan result");
        goto done;
    }
    all = NULL;
    succeeded = true;
    vr_error_clear(error);

done:
    if (all != NULL) {
        size_t index;
        for (index = 0U; index < all_count; ++index) {
            free(all[index].title);
            free(all[index].renderer);
        }
        free(all);
    }
    for (page = 0U; page < token_count; ++page) free(all_tokens[page]);
    for (page = 0U; page < queue_count; ++page) free(queue[page]);
    for (page = 0U; page < visited_count; ++page) free(visited[page]);
    free(cookies);
    free(base);
    free(sw_url);
    free(sw_cookie);
    free(browse_base);
    curl_free(escaped_key);
    free(authorization);
    free(sw_text);
    if (!succeeded) vr_youtube_home_feed_clear(feed);
    return succeeded;
}

void vr_youtube_home_feed_clear(vr_youtube_home_feed *feed) {
    size_t index;
    if (feed == NULL) return;
    for (index = 0U; index < feed->video_count; ++index) {
        free(feed->videos[index].title);
        free(feed->videos[index].renderer);
    }
    free(feed->videos);
    for (index = 0U; index < feed->stats.log_line_count; ++index)
        free(feed->stats.log_lines[index]);
    free(feed->stats.log_lines);
    memset(feed, 0, sizeof(*feed));
}

/* B158: complete, synthetic authenticated-Home browse page result adapter.
 * The live legacy fetch functions above remain unchanged. Rust uses
 * youtubei/v1/browse (not yt-dlp); this owns only the page/body state. */
#define HOME_BROWSE_BODY_MAX 12000000U
#define HOME_BROWSE_NODE_MAX 200000U
#define HOME_BROWSE_OBJECT_MAX 1024U
#define HOME_BROWSE_TEXT_MAX 8192U
/* Rust checks 50 on recursion entry, then can add 3 at one object.
 * Therefore maximum per page is 52, four pages at most 208. */
#define HOME_BROWSE_PAGE_TOKENS 52U
#define HOME_BROWSE_TOTAL_TOKENS (4U*HOME_BROWSE_PAGE_TOKENS)
typedef enum {HB_OK=0,HB_HELD,HB_INTERNAL} hb_result;
struct vr_youtube_home_browse {
    vr_youtube_home_due *claim;
    vr_youtube_home_due_options options;
    vr_youtube_home_browse_state state;
    unsigned page;
    size_t candidates,all_count,all_capacity;
    vr_youtube_home_video *all;
    char *tokens[HOME_BROWSE_TOTAL_TOKENS];
    size_t token_count,next_token;
};
static bool hb_enabled(void){
#if defined(VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_BROWSE_REVIEWED_FIXTURE_ONLY == 1 && defined(VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY) && VR_YOUTUBE_HOME_DUE_REVIEWED_FIXTURE_ONLY == 1
    return true;
#else
    return false;
#endif
}
static bool hb_active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static void hb_video_clear(vr_youtube_home_video *v){free(v->title);free(v->renderer);memset(v,0,sizeof(*v));}
void vr_youtube_home_browse_free(vr_youtube_home_browse *p){
    if(!p)return;
    for(size_t i=0;i<p->all_count;i++)hb_video_clear(&p->all[i]);
    free(p->all);
    for(size_t i=0;i<p->token_count;i++)free(p->tokens[i]);
    free(p);
}
/* serde Value maps have last duplicate key and sorted UTF-8 key ordering.
 * Check complete raw tree first (even discarded duplicate values), hold
 * outside bounded parser complexity; no recursion beyond 127 levels. */
static bool hb_tree(yyjson_val *v,unsigned depth,size_t *nodes,const atomic_bool *cancel){
    if(!v||depth>127U||*nodes>=HOME_BROWSE_NODE_MAX||!hb_active(cancel))return false;
    if(depth>=127U&&(yyjson_is_obj(v)||yyjson_is_arr(v)))return false; /* serde container recursion edge held */
    ++*nodes;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>HOME_BROWSE_OBJECT_MAX)return false;
        yyjson_obj_iter iter=yyjson_obj_iter_with(v);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&iter))!=NULL)
            if(!hb_tree(yyjson_obj_iter_get_val(key),depth+1U,nodes,cancel))return false;
    }else if(yyjson_is_arr(v)){
        yyjson_arr_iter iter=yyjson_arr_iter_with(v);yyjson_val *child;
        while((child=yyjson_arr_iter_next(&iter))!=NULL)
            if(!hb_tree(child,depth+1U,nodes,cancel))return false;
    }
    return true;
}
typedef struct {const char *key;size_t length,ordinal;yyjson_val *value;} hb_entry;
static int hb_cmp(const void *a,const void *b){
    const hb_entry *x=a,*y=b;size_t n=x->length<y->length?x->length:y->length;
    int c=memcmp(x->key,y->key,n);if(c)return c;
    if(x->length!=y->length)return x->length<y->length?-1:1;
    return (x->ordinal>y->ordinal)-(x->ordinal<y->ordinal);
}
static bool hb_same_key(const hb_entry *x,const hb_entry *y){
    return x->length==y->length&&!memcmp(x->key,y->key,x->length);
}
static hb_result hb_sorted(yyjson_val *obj,hb_entry **out,size_t *count){
    *out=NULL;*count=0;
    size_t n=yyjson_obj_size(obj);if(!n)return HB_OK;
    if(n>HOME_BROWSE_OBJECT_MAX)return HB_HELD;
    hb_entry *e=calloc(n,sizeof(*e));if(!e)return HB_INTERNAL;
    yyjson_obj_iter iter=yyjson_obj_iter_with(obj);yyjson_val *key;size_t i=0;
    while((key=yyjson_obj_iter_next(&iter))!=NULL){
        if(i>=n){free(e);return HB_HELD;}
        e[i]=(hb_entry){yyjson_get_str(key),yyjson_get_len(key),i,yyjson_obj_iter_get_val(key)};++i;
    }
    if(i!=n){free(e);return HB_HELD;}
    qsort(e,n,sizeof(*e),hb_cmp);
    size_t used=0;
    for(i=0;i<n;i++){
        if(i+1U<n&&hb_same_key(&e[i],&e[i+1U]))continue;
        e[used++]=e[i];
    }
    *out=e;*count=used;return HB_OK;
}
static yyjson_val *hb_getn(yyjson_val *v,const char *wanted,size_t n){
    if(!yyjson_is_obj(v))return NULL;
    yyjson_val *last=NULL,*key;yyjson_obj_iter iter=yyjson_obj_iter_with(v);
    while((key=yyjson_obj_iter_next(&iter))!=NULL)
        if(yyjson_get_len(key)==n&&!memcmp(yyjson_get_str(key),wanted,n))last=yyjson_obj_iter_get_val(key);
    return last;
}
static yyjson_val *hb_get(yyjson_val *v,const char *key){return hb_getn(v,key,strlen(key));}
static yyjson_val *hb_path(yyjson_val *v,const char *p){
    while(*p=='/'){
        const char *start=++p;while(*p&&*p!='/')++p;
        v=hb_getn(v,start,(size_t)(p-start));if(!v)return NULL;
    }
    return v;
}
static bool hb_string_eq(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool hb_ws(UChar32 c){
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
           (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
typedef struct {char data[HOME_BROWSE_TEXT_MAX+1U];size_t len;} hb_text;
static bool hb_append(hb_text *out,yyjson_val *v){
    if(!yyjson_is_str(v))return true;
    size_t n=yyjson_get_len(v);if(n>HOME_BROWSE_TEXT_MAX-out->len)return false;
    memcpy(out->data+out->len,yyjson_get_str(v),n);out->len+=n;out->data[out->len]=0;return true;
}
static bool hb_text_value(yyjson_val *v,hb_text *out){
    out->len=0;out->data[0]=0;
    if(yyjson_is_str(v)){
        if(!hb_append(out,v))return false;
    }else{
        yyjson_val *s=hb_get(v,"simpleText");
        if(!yyjson_is_str(s))s=hb_get(v,"content");
        if(yyjson_is_str(s)){if(!hb_append(out,s))return false;}
        else{
            yyjson_val *runs=hb_get(v,"runs");
            if(yyjson_is_arr(runs)){
                yyjson_arr_iter iter=yyjson_arr_iter_with(runs);yyjson_val *r;
                while((r=yyjson_arr_iter_next(&iter))!=NULL)if(!hb_append(out,hb_get(r,"text")))return false;
            }
        }
    }
    int32_t i=0,n=(int32_t)out->len;size_t lo=out->len,hi=0;
    while(i<n){
        int32_t old=i;UChar32 cp;
        U8_NEXT((const uint8_t*)out->data,i,n,cp);if(cp<0)return false;
        if(!hb_ws(cp)){if(lo==out->len)lo=(size_t)old;hi=(size_t)i;}
    }
    out->len=hi>lo?hi-lo:0;if(out->len)memmove(out->data,out->data+lo,out->len);
    out->data[out->len]=0;return true;
}
static bool hb_marker(const char *p,size_t n,const char *prefix,size_t maximum,bool title){
    size_t pre=strlen(prefix);if(n<pre||n>maximum||memcmp(p,prefix,pre))return false;
    for(size_t i=pre;i<n;i++){
        unsigned char c=(unsigned char)p[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||
             (title&&(c==' '||c=='\n'))))return false;
    }
    return true;
}
static hb_result hb_duration(yyjson_val *v,bool *have,uint64_t *seconds){
    static const char *const fields[]={"lengthText","thumbnailText","durationText"};
    static const char *const paths[]={"/thumbnailOverlays","/contentImage/thumbnailViewModel/overlays",
        "/contentImage/collectionThumbnailViewModel/primaryThumbnail/thumbnailViewModel/overlays"};
    hb_text text;*have=false;
    for(size_t i=0;i<3U;i++){
        if(!hb_text_value(hb_get(v,fields[i]),&text))return HB_HELD;
        if(text.len&&text.data[text.len-1U]!=':'&&parse_colon_duration(text.data,text.len,seconds)){*have=true;return HB_OK;}
    }
    for(size_t i=0;i<3U;i++){
        yyjson_val *rows=hb_path(v,paths[i]);if(!yyjson_is_arr(rows))continue;
        yyjson_arr_iter iter=yyjson_arr_iter_with(rows);yyjson_val *r;
        while((r=yyjson_arr_iter_next(&iter))!=NULL){
            if(!hb_text_value(hb_path(r,"/thumbnailOverlayTimeStatusRenderer/text"),&text))return HB_HELD;
            if(text.len&&text.data[text.len-1U]!=':'&&parse_colon_duration(text.data,text.len,seconds)){*have=true;return HB_OK;}
        }
    }
    return HB_OK;
}
static bool hb_short(yyjson_val *v,const char *renderer){
    if(!strcmp(renderer,"shortsLockupViewModel")||!strcmp(renderer,"reelItemRenderer")||
       hb_path(v,"/navigationEndpoint/reelWatchEndpoint/videoId")||
       hb_path(v,"/onTap/innertubeCommand/reelWatchEndpoint/videoId")||
       hb_path(v,"/rendererContext/commandContext/onTap/innertubeCommand/reelWatchEndpoint/videoId"))return true;
    yyjson_val *url=hb_path(v,"/navigationEndpoint/commandMetadata/webCommandMetadata/url");
    if(yyjson_is_str(url)&&memmem(yyjson_get_str(url),yyjson_get_len(url),"/shorts/",8U))return true;
    yyjson_val *rows=hb_get(v,"thumbnailOverlays");if(!yyjson_is_arr(rows))return false;
    yyjson_arr_iter iter=yyjson_arr_iter_with(rows);yyjson_val *r;
    while((r=yyjson_arr_iter_next(&iter))!=NULL)
        if(hb_string_eq(hb_path(r,"/thumbnailOverlayTimeStatusRenderer/style"),"SHORTS"))return true;
    return false;
}
static hb_result hb_video(yyjson_val *v,const char *renderer,size_t renderer_len,vr_youtube_home_video *out,bool *present){
    *present=false;memset(out,0,sizeof(*out));
    if(memchr(renderer,0,renderer_len)||!renderer_is_video(renderer)||hb_get(v,"playlistId"))return HB_OK;
    yyjson_val *id=NULL;
    if(!strcmp(renderer,"lockupViewModel")){
        yyjson_val *type=hb_get(v,"contentType");
        if(yyjson_is_str(type)&&!hb_string_eq(type,"LOCKUP_CONTENT_TYPE_VIDEO"))return HB_OK;
        id=hb_get(v,"contentId");if(!id)id=hb_path(v,"/rendererContext/commandContext/onTap/innertubeCommand/watchEndpoint/videoId");
    }else if(!strcmp(renderer,"shortsLockupViewModel")){
        id=hb_path(v,"/onTap/innertubeCommand/reelWatchEndpoint/videoId");if(!id)id=hb_path(v,"/navigationEndpoint/reelWatchEndpoint/videoId");
    }else{
        id=hb_get(v,"videoId");if(!id)id=hb_path(v,"/navigationEndpoint/watchEndpoint/videoId");
        if(!id)id=hb_path(v,"/onTap/innertubeCommand/watchEndpoint/videoId");
    }
    if(!yyjson_is_str(id)||!valid_video_id(yyjson_get_str(id),yyjson_get_len(id)))return HB_OK;
    static const char *const paths[]={"/title","/metadata/lockupMetadataViewModel/title","/overlayMetadata/primaryText","/headline"};
    hb_text title;
    for(size_t i=0;i<4U;i++){
        if(!hb_text_value(hb_path(v,paths[i]),&title))return HB_HELD;
        if(title.len)break;
    }
    if(!title.len&&!hb_get(v,"thumbnail")&&!hb_get(v,"contentImage"))return HB_OK;
    /* Synthetic identities/titles only. Hold a real-looking row rather
     * than retaining arbitrary provider strings in B123 history/logs. */
    if(memcmp(yyjson_get_str(id),"fixture",7U)||(title.len&&!hb_marker(title.data,title.len,"fixture-title-",256U,true)))return HB_HELD;
    memcpy(out->id,yyjson_get_str(id),11U);out->id[11]=0;
    out->is_short=hb_short(v,renderer);
    hb_result r=hb_duration(v,&out->has_duration,&out->duration_seconds);if(r!=HB_OK)return r;
    out->title=strdup(title.data);out->renderer=strdup(renderer);
    if(!out->title||!out->renderer){hb_video_clear(out);return HB_INTERNAL;}
    *present=true;return HB_OK;
}
static hb_result hb_collect(yyjson_val *v,const char *renderer,size_t renderer_len,
    vr_youtube_home_video *page,size_t *count,size_t cap,unsigned depth,const atomic_bool *cancel){
    if(depth>75U||*count>=cap)return HB_OK;
    if(!hb_active(cancel))return HB_HELD;
    vr_youtube_home_video video;bool present;
    hb_result r=hb_video(v,renderer,renderer_len,&video,&present);if(r!=HB_OK)return r;
    if(present){
        bool duplicate=false;for(size_t i=0;i<*count;i++)if(!strcmp(page[i].id,video.id))duplicate=true;
        if(duplicate)hb_video_clear(&video);else page[(*count)++]=video;
    }
    if(*count>=cap)return HB_OK;
    if(yyjson_is_obj(v)){
        hb_entry *e;size_t n;r=hb_sorted(v,&e,&n);if(r!=HB_OK)return r;
        for(size_t i=0;i<n&&*count<cap;i++){
            r=hb_collect(e[i].value,e[i].key,e[i].length,page,count,cap,depth+1U,cancel);
            if(r!=HB_OK)break;
        }
        free(e);return r;
    }
    if(yyjson_is_arr(v)){
        yyjson_arr_iter iter=yyjson_arr_iter_with(v);yyjson_val *child;
        while(*count<cap&&(child=yyjson_arr_iter_next(&iter))!=NULL){
            r=hb_collect(child,renderer,renderer_len,page,count,cap,depth+1U,cancel);
            if(r!=HB_OK)return r;
        }
    }
    return HB_OK;
}
static hb_result hb_tokens(yyjson_val *v,char **tokens,size_t *count,unsigned depth,const atomic_bool *cancel){
    if(depth>75U||*count>=50U)return HB_OK;
    if(!hb_active(cancel))return HB_HELD;
    hb_result r=HB_OK;
    if(yyjson_is_obj(v)){
        static const char *const direct[]={"continuationCommand","nextContinuationData","reloadContinuationData"};
        for(size_t i=0;i<3U;i++){
            yyjson_val *x=hb_get(v,direct[i]),*t=hb_get(x,"token");if(!t)t=hb_get(x,"continuation");
            if(!yyjson_is_str(t))continue;
            size_t n=yyjson_get_len(t);const char *str=yyjson_get_str(t);
            if(!n||n>4096U)continue;
            if(!hb_marker(str,n,"fixture-cont-",96U,false))return HB_HELD;
            bool duplicate=false;for(size_t j=0;j<*count;j++)if(strlen(tokens[j])==n&&!memcmp(tokens[j],str,n))duplicate=true;
            if(!duplicate){
                if(*count>=HOME_BROWSE_PAGE_TOKENS)return HB_HELD;
                tokens[*count]=strndup(str,n);if(!tokens[*count])return HB_INTERNAL;++*count;
            }
        }
        hb_entry *e;size_t n;r=hb_sorted(v,&e,&n);if(r!=HB_OK)return r;
        for(size_t i=0;i<n;i++){
            r=hb_tokens(e[i].value,tokens,count,depth+1U,cancel);if(r!=HB_OK)break;
        }
        free(e);return r;
    }
    if(yyjson_is_arr(v)){
        yyjson_arr_iter iter=yyjson_arr_iter_with(v);yyjson_val *child;
        while((child=yyjson_arr_iter_next(&iter))!=NULL){r=hb_tokens(child,tokens,count,depth+1U,cancel);if(r!=HB_OK)return r;}
    }
    return HB_OK;
}
bool vr_youtube_home_browse_begin(vr_youtube_home_due *claim,const vr_youtube_home_browse_gate *gate,
    vr_youtube_home_browse **out,vr_error *e){
    vr_youtube_home_due_options options;
    if(!hb_enabled()||!gate||!gate->independently_reviewed_synthetic_pages||!out||*out||!e||
       !vr_youtube_home_due_view(claim,&options)||options.limit<1U||options.limit>100U||options.min_duration_seconds>86400U){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"synthetic Home browse gate or claim held");return false;
    }
    vr_youtube_home_browse *p=calloc(1,sizeof(*p));if(!p){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"synthetic Home browse owner allocation failed");return false;}
    p->claim=claim;p->options=options;p->state=VR_HOME_BROWSE_NEEDS_PAGE;p->candidates=options.long_only?options.limit*8U:options.limit;
    if(options.long_only){if(p->candidates<80U)p->candidates=80U;if(p->candidates>400U)p->candidates=400U;}
    p->all_capacity=options.long_only?4U*p->candidates:options.limit;
    p->all=calloc(p->all_capacity,sizeof(*p->all));
    if(!p->all){vr_youtube_home_browse_free(p);vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"synthetic Home candidate allocation failed");return false;}
    *out=p;vr_error_clear(e);return true;
}
vr_youtube_home_browse_state vr_youtube_home_browse_get_state(const vr_youtube_home_browse *p){
    return hb_enabled()&&p?p->state:VR_HOME_BROWSE_HELD;
}
bool vr_youtube_home_browse_next(const vr_youtube_home_browse *p,vr_youtube_home_browse_intent *out){
    if(!hb_enabled()||!p||!out||p->state!=VR_HOME_BROWSE_NEEDS_PAGE||p->page>=4U)return false;
    *out=(vr_youtube_home_browse_intent){.page=p->page};
    if(p->page){
        if(p->next_token>=p->token_count)return false;
        out->synthetic_continuation=p->tokens[p->next_token];out->continuation_length=strlen(out->synthetic_continuation);
    }
    return true;
}
static vr_youtube_home_browse_state hb_stop(vr_youtube_home_browse *p,vr_youtube_home_browse_state state,vr_error *e,const char *detail){
    if(p&&p->state==VR_HOME_BROWSE_NEEDS_PAGE)p->state=state;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",detail);return state;
}
vr_youtube_home_browse_state vr_youtube_home_browse_accept(vr_youtube_home_browse *p,
    const vr_youtube_home_browse_page *input,const atomic_bool *cancel,vr_error *e){
    if(!hb_enabled()||!p||p->state!=VR_HOME_BROWSE_NEEDS_PAGE)return VR_HOME_BROWSE_HELD;
    vr_youtube_home_browse_intent expected;
    if(!input||!e||!hb_active(cancel)||!vr_youtube_home_browse_next(p,&expected)||
       input->page!=expected.page||input->continuation_length!=expected.continuation_length||
       (input->continuation_length&&(!input->synthetic_continuation||memcmp(input->synthetic_continuation,expected.synthetic_continuation,input->continuation_length)))||
       (!input->continuation_length&&input->synthetic_continuation)||
       (!input->body&&input->body_length))
        return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse page identity held");
    if(!input->complete_delivery){
        if(input->http_status||input->body||input->body_length||input->content_length_known||input->content_length)
            return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse incomplete event held");
        return hb_stop(p,VR_HOME_BROWSE_FAILED,e,"synthetic Home browse delivery failed");
    }
    if(input->http_status<200U||input->http_status>599U||(!input->content_length_known&&input->content_length))
        return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse status/framing held");
    if(input->http_status>=300U||(input->content_length_known&&input->content_length>HOME_BROWSE_BODY_MAX)||
       input->body_length>HOME_BROWSE_BODY_MAX)
        return hb_stop(p,VR_HOME_BROWSE_FAILED,e,"synthetic Home browse delivery failed");
    if(input->content_length_known&&input->content_length!=(uint64_t)input->body_length)
        return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse framing held");
    if(!input->body_length)return hb_stop(p,VR_HOME_BROWSE_FAILED,e,"invalid synthetic Home browse JSON");
    yyjson_read_err read_error={0};
    yyjson_doc *doc=yyjson_read_opts((char*)(void*)input->body,input->body_length,0,NULL,&read_error);
    if(!doc){
        if(read_error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION||read_error.code==YYJSON_READ_ERROR_INVALID_NUMBER||read_error.code==YYJSON_READ_ERROR_DEPTH)
            return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse parser envelope held");
        return hb_stop(p,VR_HOME_BROWSE_FAILED,e,"invalid synthetic Home browse JSON");
    }
    size_t nodes=0,page_count=0,token_count=0;
    char *tokens[HOME_BROWSE_PAGE_TOKENS]={0};
    vr_youtube_home_video *page=calloc(p->candidates,sizeof(*page));
    hb_result r=page?HB_OK:HB_INTERNAL;
    yyjson_val *root=yyjson_doc_get_root(doc);
    if(r==HB_OK&&!hb_tree(root,0,&nodes,cancel))r=HB_HELD;
    if(r==HB_OK)r=hb_collect(root,"",0,page,&page_count,p->candidates,0,cancel);
    if(r==HB_OK)r=hb_tokens(root,tokens,&token_count,0,cancel);
    yyjson_doc_free(doc);
    if(r==HB_OK&&!hb_active(cancel))r=HB_HELD;
    if(r==HB_OK){
        if(p->page)++p->next_token;
        for(size_t i=0;i<page_count;i++){
            bool duplicate=false;for(size_t j=0;j<p->all_count;j++)if(!strcmp(p->all[j].id,page[i].id))duplicate=true;
            if(!duplicate){
                if(p->all_count>=p->all_capacity){r=HB_HELD;break;}
                p->all[p->all_count++]=page[i];memset(&page[i],0,sizeof(page[i]));
            }
            if(!p->options.long_only&&p->all_count>=p->candidates)break;
        }
        for(size_t i=0;r==HB_OK&&i<token_count;i++){
            bool duplicate=false;for(size_t j=0;j<p->token_count;j++)if(!strcmp(tokens[i],p->tokens[j]))duplicate=true;
            if(!duplicate){
                if(p->token_count>=HOME_BROWSE_TOTAL_TOKENS){r=HB_HELD;break;}
                p->tokens[p->token_count++]=tokens[i];tokens[i]=NULL;
            }
        }
    }
    for(size_t i=0;i<page_count;i++)hb_video_clear(&page[i]);
    free(page);for(size_t i=0;i<token_count;i++)free(tokens[i]);
    if(r!=HB_OK)return hb_stop(p,VR_HOME_BROWSE_HELD,e,"synthetic Home browse parser/marker/budget held");
    ++p->page;
    if(p->page>=4U||p->next_token>=p->token_count||
       (!p->options.long_only&&p->all_count>=p->options.limit)||
       (p->options.long_only&&p->all_count>=p->candidates&&eligible_count(p->all,p->all_count,true,p->options.min_duration_seconds)>=p->options.limit))
        p->state=VR_HOME_BROWSE_READY;
    vr_error_clear(e);return p->state;
}
bool vr_youtube_home_browse_apply(vr_youtube_home_browse **owner,vr_youtube_home_due *claim,
    const atomic_bool *cancel,vr_youtube_home_browse_state *outcome,char **json,size_t *len,vr_error *e){
    if(outcome)*outcome=VR_HOME_BROWSE_HELD;
    if(!hb_enabled()||!owner||!*owner||!claim||!outcome||!json||*json||!len||!e||!hb_active(cancel))return false;
    vr_youtube_home_browse *p=*owner;vr_youtube_home_due_options options;
    if(p->claim!=claim||!vr_youtube_home_due_view(claim,&options)||
       options.limit!=p->options.limit||options.long_only!=p->options.long_only||options.min_duration_seconds!=p->options.min_duration_seconds||
       (p->state!=VR_HOME_BROWSE_READY&&p->state!=VR_HOME_BROWSE_FAILED))return false;
    *owner=NULL;*outcome=p->state;*len=0;
    bool ok=false;
    if(p->state==VR_HOME_BROWSE_FAILED)ok=vr_youtube_home_due_fail(claim,VR_HOME_DUE_EXECUTION_ERROR,e);
    else{
        vr_youtube_home_feed feed={0};
        if(filter_videos(p->all,p->all_count,options.limit,options.long_only,options.min_duration_seconds,&feed)){
            p->all=NULL;p->all_count=0;
            if(hb_active(cancel))ok=vr_youtube_home_due_consume(claim,&feed,cancel,json,len,e);
            else *outcome=VR_HOME_BROWSE_HELD;
        }else{*outcome=VR_HOME_BROWSE_HELD;vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"synthetic Home selection allocation failed");}
        vr_youtube_home_feed_clear(&feed);
    }
    vr_youtube_home_browse_free(p);return ok;
}
