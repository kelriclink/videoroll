#define _GNU_SOURCE

#include "videoroll/settings_youtube.h"

#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/secret_compat.h"

#include <curl/curl.h>

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define VR_YOUTUBE_JSON_LIMIT (4U * 1024U * 1024U)
#define VR_YOUTUBE_MAX_COOKIES 200000U
#define VR_YOUTUBE_MAX_PROXY 512U
#define VR_YOUTUBE_COOKIE_KEY "cookies_txt_enc"
#define VR_YOUTUBE_SETTING_KEY "youtube.settings"

static bool ensure_youtube_curl(vr_error *error) {
    return vr_curl_runtime_init(error);
}

typedef struct {
    size_t start;
    size_t end;
} vr_text_span;

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} vr_text_buffer;

typedef struct {
    size_t count;
    size_t domains_count;
    bool has_auth;
    bool has_visitor_info;
    bool has_bot_check_bypass;
} vr_cookie_summary;

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width, uint32_t *codepoint) {
    size_t needed;
    uint32_t value;
    size_t index;
    unsigned char first;
    if (remaining == 0U) return false;
    first = text[0];
    if (first < 0x80U) {
        *width = 1U;
        *codepoint = first;
        return true;
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        needed = 2U;
        value = (uint32_t)(first & 0x1FU);
    } else if (first >= 0xE0U && first <= 0xEFU) {
        needed = 3U;
        value = (uint32_t)(first & 0x0FU);
    } else if (first >= 0xF0U && first <= 0xF4U) {
        needed = 4U;
        value = (uint32_t)(first & 0x07U);
    } else {
        return false;
    }
    if (remaining < needed) return false;
    for (index = 1U; index < needed; ++index) {
        if ((text[index] & 0xC0U) != 0x80U) return false;
        value = (value << 6U) | (uint32_t)(text[index] & 0x3FU);
    }
    if ((needed == 3U && value < 0x800U) ||
        (needed == 4U && value < 0x10000U) ||
        (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) return false;
    *width = needed;
    *codepoint = value;
    return true;
}

static bool unicode_whitespace(uint32_t codepoint) {
    return (codepoint >= 0x09U && codepoint <= 0x0DU) || codepoint == 0x20U ||
           codepoint == 0x85U || codepoint == 0xA0U || codepoint == 0x1680U ||
           (codepoint >= 0x2000U && codepoint <= 0x200AU) ||
           codepoint == 0x2028U || codepoint == 0x2029U || codepoint == 0x202FU ||
           codepoint == 0x205FU || codepoint == 0x3000U;
}

static bool text_bounds(const char *text, size_t length, vr_text_span *span,
                        size_t *character_count) {
    size_t cursor = 0U;
    size_t first = length;
    size_t last = 0U;
    size_t count = 0U;
    size_t last_count = 0U;
    while (cursor < length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, length - cursor,
                         &width, &codepoint)) return false;
        if (!unicode_whitespace(codepoint)) {
            if (first == length) first = cursor;
            last = cursor + width;
            last_count = count + 1U;
        }
        if (first != length) ++count;
        cursor += width;
    }
    span->start = first == length ? 0U : first;
    span->end = first == length ? 0U : last;
    if (character_count != NULL) *character_count = first == length ? 0U : last_count;
    return true;
}

static bool utf8_count(const char *text, size_t length, size_t *count) {
    size_t cursor = 0U;
    size_t characters = 0U;
    while (cursor < length) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, length - cursor,
                         &width, &codepoint)) return false;
        ++characters;
        cursor += width;
    }
    *count = characters;
    return true;
}

static bool utf8_prefix_length(const char *text, size_t length,
                               size_t max_characters, size_t *prefix_length) {
    size_t cursor = 0U;
    size_t count = 0U;
    while (cursor < length && count < max_characters) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, length - cursor,
                         &width, &codepoint)) return false;
        cursor += width;
        ++count;
    }
    *prefix_length = cursor;
    return true;
}

static bool buffer_reserve(vr_text_buffer *buffer, size_t extra) {
    size_t wanted;
    size_t capacity;
    char *resized;
    if (extra > SIZE_MAX - buffer->length - 1U) return false;
    wanted = buffer->length + extra + 1U;
    if (wanted <= buffer->capacity) return true;
    capacity = buffer->capacity == 0U ? 128U : buffer->capacity;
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

static bool buffer_append(vr_text_buffer *buffer, const char *text, size_t length) {
    if (!buffer_reserve(buffer, length)) return false;
    if (length != 0U) memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static void buffer_clear(vr_text_buffer *buffer, bool sensitive) {
    if (sensitive && buffer->data != NULL) vr_crypto_clear(buffer->data, buffer->capacity);
    free(buffer->data);
    memset(buffer, 0, sizeof(*buffer));
}

static bool span_trim(const char *text, vr_text_span input, vr_text_span *output) {
    vr_text_span adjusted;
    if (!text_bounds(text + input.start, input.end - input.start, &adjusted, NULL)) return false;
    output->start = input.start + adjusted.start;
    output->end = input.start + adjusted.end;
    return true;
}

static bool span_starts(const char *text, vr_text_span span, const char *prefix) {
    size_t length = strlen(prefix);
    return span.end - span.start >= length &&
           memcmp(text + span.start, prefix, length) == 0;
}

static bool buffer_append_span(vr_text_buffer *buffer, const char *text,
                               vr_text_span span) {
    return buffer_append(buffer, text + span.start, span.end - span.start);
}

static bool parse_i64_span(const char *text, vr_text_span span, int64_t *value) {
    char *copy;
    char *end = NULL;
    long long parsed;
    size_t length = span.end - span.start;
    if (length == 0U || length > 64U) return false;
    copy = malloc(length + 1U);
    if (copy == NULL) return false;
    memcpy(copy, text + span.start, length);
    copy[length] = '\0';
    errno = 0;
    parsed = strtoll(copy, &end, 10);
    if (errno != 0 || end == copy || *end != '\0') {
        free(copy);
        return false;
    }
    free(copy);
    *value = (int64_t)parsed;
    return true;
}

static bool ascii_case_equals(const char *text, vr_text_span span,
                              const char *literal) {
    size_t index;
    size_t length = strlen(literal);
    if (span.end - span.start != length) return false;
    for (index = 0U; index < length; ++index) {
        unsigned char left = (unsigned char)text[span.start + index];
        unsigned char right = (unsigned char)literal[index];
        if (left >= (unsigned char)'a' && left <= (unsigned char)'z')
            left = (unsigned char)(left - ('a' - 'A'));
        if (left != right) return false;
    }
    return true;
}

static bool normalize_proxy(const char *input, size_t input_length,
                            char **proxy, size_t *proxy_length, vr_error *error) {
    vr_text_span whole = {0U, input_length};
    vr_text_span trimmed;
    CURLU *url = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *path = NULL;
    char *query = NULL;
    char *fragment = NULL;
    char *password = NULL;
    char *copy = NULL;
    size_t cursor;
    bool valid = false;

    *proxy = NULL;
    *proxy_length = 0U;
    if (!ensure_youtube_curl(error)) return false;
    if (!text_bounds(input, input_length, &trimmed, NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube proxy URL invalid or too long");
        return false;
    }
    whole.start = trimmed.start;
    whole.end = trimmed.end;
    if (whole.start == whole.end) {
        copy = calloc(1U, 1U);
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube proxy");
            return false;
        }
        *proxy = copy;
        return true;
    }
    if (whole.end - whole.start > VR_YOUTUBE_MAX_PROXY) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube proxy URL invalid or too long");
        return false;
    }
    for (cursor = whole.start; cursor < whole.end;) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)input + cursor, whole.end - cursor,
                         &width, &codepoint) || codepoint <= 0x1FU ||
            (codepoint >= 0x7FU && codepoint <= 0x9FU)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube proxy URL invalid or too long");
            return false;
        }
        cursor += width;
    }
    copy = malloc(whole.end - whole.start + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube proxy");
        return false;
    }
    memcpy(copy, input + whole.start, whole.end - whole.start);
    copy[whole.end - whole.start] = '\0';
    url = curl_url();
    if (url == NULL || curl_url_set(url, CURLUPART_URL, copy,
                                    CURLU_NON_SUPPORT_SCHEME) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube proxy must be an explicit URL");
        goto done;
    }
    if (curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK || host == NULL || host[0] == '\0') {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube proxy must be an explicit URL");
        goto done;
    }
    if (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0 &&
        strcmp(scheme, "socks5") != 0 && strcmp(scheme, "socks5h") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "proxy scheme must be http,https,socks5 or socks5h");
        goto done;
    }
    if ((curl_url_get(url, CURLUPART_USER, &user, 0U) == CURLUE_OK &&
         user != NULL && user[0] != '\0') ||
        curl_url_get(url, CURLUPART_PASSWORD, &password, 0U) == CURLUE_OK ||
        (curl_url_get(url, CURLUPART_PATH, &path, 0U) == CURLUE_OK &&
         path != NULL && path[0] != '\0' && strcmp(path, "/") != 0) ||
        curl_url_get(url, CURLUPART_QUERY, &query, 0U) == CURLUE_OK ||
        curl_url_get(url, CURLUPART_FRAGMENT, &fragment, 0U) == CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "proxy URL cannot include credentials, path, query or fragment");
        goto done;
    }
    *proxy = copy;
    *proxy_length = whole.end - whole.start;
    copy = NULL;
    valid = true;
    vr_error_clear(error);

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
    return valid;
}

static size_t split_cookie_fields(const char *text, vr_text_span line,
                                  vr_text_span fields[7]) {
    size_t cursor = line.start;
    size_t count = 0U;
    bool tabs = memchr(text + line.start, '\t', line.end - line.start) != NULL;
    if (tabs) {
        size_t field_start = cursor;
        while (cursor < line.end) {
            if (text[cursor] == '\t') {
                if (count < 7U) {
                    fields[count].start = field_start;
                    fields[count].end = cursor;
                }
                ++count;
                field_start = cursor + 1U;
            }
            ++cursor;
        }
        if (count < 7U) {
            fields[count].start = field_start;
            fields[count].end = line.end;
        }
        return count + 1U;
    }
    while (cursor < line.end) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)text + cursor, line.end - cursor,
                         &width, &codepoint)) return 0U;
        if (unicode_whitespace(codepoint)) {
            cursor += width;
            continue;
        }
        if (count >= 7U) return count + 1U;
        fields[count].start = cursor;
        while (cursor < line.end) {
            if (!decode_utf8((const unsigned char *)text + cursor, line.end - cursor,
                             &width, &codepoint)) return 0U;
            if (unicode_whitespace(codepoint)) break;
            cursor += width;
        }
        fields[count].end = cursor;
        ++count;
    }
    return count;
}

static bool line_push(vr_text_span *lines, size_t capacity,
                      size_t *count, size_t start, size_t end) {
    if (*count >= capacity) return false;
    lines[*count].start = start;
    lines[*count].end = end;
    ++*count;
    return true;
}

static bool normalize_cookies(const char *raw, size_t raw_length,
                              char **normalized, size_t *normalized_length,
                              vr_error *error) {
    static const char header[] =
        "# Netscape HTTP Cookie File\n"
        "# http://curl.haxx.se/rfc/cookie_spec.html\n"
        "# This is a generated file!  Do not edit.\n\n";
    static const char bom[] = "\xEF\xBB\xBF";
    vr_text_buffer newlines = {0};
    vr_text_buffer content = {0};
    vr_text_buffer output = {0};
    vr_text_span raw_trimmed;
    vr_text_span *lines = NULL;
    size_t line_capacity = 1U;
    size_t line_count = 0U;
    size_t content_lines = 0U;
    size_t cursor;
    size_t index;
    size_t character_count = 0U;
    bool ok = false;

    *normalized = NULL;
    *normalized_length = 0U;
    if (raw == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies.txt is not valid UTF-8");
        return false;
    }
    while (raw_length >= sizeof(bom) - 1U &&
           memcmp(raw, bom, sizeof(bom) - 1U) == 0) {
        raw += sizeof(bom) - 1U;
        raw_length -= sizeof(bom) - 1U;
    }
    if (!text_bounds(raw, raw_length, &raw_trimmed, NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies.txt is not valid UTF-8");
        return false;
    }
    if (raw_trimmed.start == raw_trimmed.end) {
        char *empty = calloc(1U, 1U);
        if (empty == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize cookies.txt");
            return false;
        }
        *normalized = empty;
        return true;
    }
    for (cursor = 0U; cursor < raw_length; ++cursor) {
        if (raw[cursor] == '\r') {
            if (cursor + 1U < raw_length && raw[cursor + 1U] == '\n') ++cursor;
            if (!buffer_append(&newlines, "\n", 1U)) goto allocation_error;
        } else if (!buffer_append(&newlines, raw + cursor, 1U)) {
            goto allocation_error;
        }
    }
    for (cursor = 0U; cursor < newlines.length; ++cursor) {
        if (newlines.data[cursor] == '\n') ++line_capacity;
    }
    if (newlines.length == 0U) line_capacity = 1U;
    lines = calloc(line_capacity, sizeof(*lines));
    if (lines == NULL) goto allocation_error;
    if (newlines.length != 0U) {
        size_t start = 0U;
        for (cursor = 0U; cursor < newlines.length; ++cursor) {
            if (newlines.data[cursor] == '\n') {
                if (!line_push(lines, line_capacity, &line_count, start, cursor)) goto allocation_error;
                start = cursor + 1U;
            }
        }
        if (start < newlines.length &&
            !line_push(lines, line_capacity, &line_count, start, newlines.length)) goto allocation_error;
    }
    index = 0U;
    while (index < line_count) {
        vr_text_span trimmed;
        if (!span_trim(newlines.data, lines[index], &trimmed)) goto invalid_utf8;
        if (trimmed.start != trimmed.end) break;
        ++index;
    }
    if (index < line_count) {
        vr_text_span trimmed;
        if (!span_trim(newlines.data, lines[index], &trimmed)) goto invalid_utf8;
        if (span_starts(newlines.data, trimmed, "# Netscape HTTP Cookie File") ||
            span_starts(newlines.data, trimmed, "# HTTP Cookie File")) {
            ++index;
            while (index < line_count) {
                vr_text_span line;
                if (!span_trim(newlines.data, lines[index], &line)) goto invalid_utf8;
                if (line.start == line.end) {
                    ++index;
                    break;
                }
                if (span_starts(newlines.data, line, "#") &&
                    !span_starts(newlines.data, line, "#HttpOnly_")) {
                    ++index;
                    continue;
                }
                break;
            }
        }
    }
    for (; index < line_count; ++index) {
        vr_text_span line;
        vr_text_span fields[7];
        size_t field_count;
        bool http_only = false;
        if (!span_trim(newlines.data, lines[index], &line)) goto invalid_utf8;
        if (content_lines != 0U && !buffer_append(&content, "\n", 1U)) goto allocation_error;
        ++content_lines;
        if (line.start == line.end) continue;
        if (span_starts(newlines.data, line, "#HttpOnly_")) {
            http_only = true;
            line.start += sizeof("#HttpOnly_") - 1U;
        } else if (span_starts(newlines.data, line, "#")) {
            if (!buffer_append_span(&content, newlines.data, line)) goto allocation_error;
            continue;
        }
        field_count = split_cookie_fields(newlines.data, line, fields);
        if (field_count != 7U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Netscape cookie fields");
            goto done;
        }
        {
            vr_text_span domain;
            vr_text_span flag;
            bool include_subdomains;
            int64_t expiry;
            if (!span_trim(newlines.data, fields[0], &domain) ||
                !span_trim(newlines.data, fields[1], &flag)) goto invalid_utf8;
            if (!ascii_case_equals(newlines.data, flag, "TRUE") &&
                !ascii_case_equals(newlines.data, flag, "FALSE")) {
                include_subdomains = span_starts(newlines.data, domain, ".");
            } else {
                include_subdomains = ascii_case_equals(newlines.data, flag, "TRUE");
            }
            if (span_starts(newlines.data, domain, ".")) include_subdomains = true;
            if (include_subdomains && !span_starts(newlines.data, domain, ".")) {
                for (cursor = domain.start; cursor < domain.end; ++cursor) {
                    if (newlines.data[cursor] == '.') break;
                }
                if (cursor == domain.end) {
                    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Netscape cookie fields");
                    goto done;
                }
            }
            if (include_subdomains != span_starts(newlines.data, domain, ".")) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Netscape cookie fields");
                goto done;
            }
            if (fields[4].start != fields[4].end &&
                !parse_i64_span(newlines.data, fields[4], &expiry)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Netscape cookie fields");
                goto done;
            }
            if (http_only && !buffer_append(&content, "#HttpOnly_", 10U)) goto allocation_error;
            if (include_subdomains && !span_starts(newlines.data, domain, ".") &&
                !buffer_append(&content, ".", 1U)) goto allocation_error;
            if (!buffer_append_span(&content, newlines.data, domain)) {
                goto allocation_error;
            }
            if (!buffer_append(&content, "\t", 1U) ||
                !buffer_append(&content, include_subdomains ? "TRUE" : "FALSE",
                               include_subdomains ? 4U : 5U)) goto allocation_error;
            for (cursor = 2U; cursor < 7U; ++cursor) {
                if (!buffer_append(&content, "\t", 1U) ||
                    !buffer_append_span(&content, newlines.data, fields[cursor]))
                    goto allocation_error;
            }
        }
    }
    {
        size_t trimmed_end = content.length;
        while (trimmed_end > 0U) {
            size_t cursor_start = trimmed_end - 1U;
            while (cursor_start > 0U &&
                   (((unsigned char)content.data[cursor_start] & 0xC0U) == 0x80U)) --cursor_start;
            {
                size_t width = 0U;
                uint32_t codepoint = 0U;
                if (!decode_utf8((const unsigned char *)content.data + cursor_start,
                                 trimmed_end - cursor_start, &width, &codepoint)) goto invalid_utf8;
                if (!unicode_whitespace(codepoint)) break;
                trimmed_end = cursor_start;
            }
        }
        if (!buffer_append(&output, header, sizeof(header) - 1U) ||
            !buffer_append(&output, content.data == NULL ? "" : content.data, trimmed_end) ||
            !buffer_append(&output, "\n", 1U)) goto allocation_error;
    }
    if (!utf8_count(output.data, output.length, &character_count)) goto invalid_utf8;
    if (character_count > VR_YOUTUBE_MAX_COOKIES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies.txt exceeds limit");
        goto done;
    }
    *normalized = output.data;
    *normalized_length = output.length;
    output.data = NULL;
    output.length = 0U;
    output.capacity = 0U;
    ok = true;
    vr_error_clear(error);
    goto done;

invalid_utf8:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies.txt is not valid UTF-8");
    goto done;
allocation_error:
    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize cookies.txt");
done:
    free(lines);
    buffer_clear(&newlines, true);
    buffer_clear(&content, true);
    buffer_clear(&output, true);
    return ok;
}

static bool cookie_name_is(const char *text, vr_text_span span, const char *name) {
    size_t name_length = strlen(name);
    return span.end - span.start == name_length &&
           memcmp(text + span.start, name, name_length) == 0;
}

static int compare_domain_strings(const void *left, const void *right) {
    const char *const *left_text = left;
    const char *const *right_text = right;
    return strcmp(*left_text, *right_text);
}

static bool summarize_cookies(const char *cookies, size_t cookies_length,
                              vr_cookie_summary *summary, vr_error *error) {
    char **domains = NULL;
    size_t domain_count = 0U;
    size_t line_count = 0U;
    size_t cursor = 0U;
    size_t index;

    memset(summary, 0, sizeof(*summary));
    for (cursor = 0U; cursor < cookies_length; ++cursor) {
        if (cookies[cursor] == '\n') ++line_count;
    }
    if (line_count == 0U) return true;
    domains = calloc(line_count, sizeof(*domains));
    if (domains == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to summarize YouTube cookies");
        return false;
    }
    cursor = 0U;
    while (cursor < cookies_length) {
        size_t end = cursor;
        vr_text_span line;
        vr_text_span fields[7];
        size_t field_count;
        while (end < cookies_length && cookies[end] != '\n') ++end;
        line.start = cursor;
        line.end = end;
        cursor = end < cookies_length ? end + 1U : end;
        if (span_starts(cookies, line, "#") && !span_starts(cookies, line, "#HttpOnly_")) continue;
        field_count = split_cookie_fields(cookies, line, fields);
        if (field_count != 7U) continue;
        ++summary->count;
        if (span_starts(cookies, fields[0], "#HttpOnly_"))
            fields[0].start += sizeof("#HttpOnly_") - 1U;
        {
            vr_text_span domain;
            vr_text_span name = fields[5];
            size_t domain_length;
            char *copy;
            size_t byte;
            if (!span_trim(cookies, fields[0], &domain)) continue;
            while (domain.start < domain.end && cookies[domain.start] == '.') ++domain.start;
            domain_length = domain.end - domain.start;
            if (domain_length != 0U) {
                copy = malloc(domain_length + 1U);
                if (copy == NULL) {
                    vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                                 "unable to summarize YouTube cookies");
                    goto failure;
                }
                memcpy(copy, cookies + domain.start, domain_length);
                copy[domain_length] = '\0';
                for (byte = 0U; byte < domain_length; ++byte) {
                    unsigned char value = (unsigned char)copy[byte];
                    if (value >= (unsigned char)'A' && value <= (unsigned char)'Z')
                        copy[byte] = (char)(value + ('a' - 'A'));
                }
                domains[domain_count++] = copy;
            }
            summary->has_auth = summary->has_auth ||
                cookie_name_is(cookies, name, "SID") ||
                cookie_name_is(cookies, name, "HSID") ||
                cookie_name_is(cookies, name, "SSID") ||
                cookie_name_is(cookies, name, "APISID") ||
                cookie_name_is(cookies, name, "SAPISID") ||
                cookie_name_is(cookies, name, "__Secure-1PSID") ||
                cookie_name_is(cookies, name, "__Secure-3PSID") ||
                cookie_name_is(cookies, name, "__Secure-1PAPISID") ||
                cookie_name_is(cookies, name, "__Secure-3PAPISID") ||
                cookie_name_is(cookies, name, "LOGIN_INFO");
            summary->has_visitor_info = summary->has_visitor_info ||
                cookie_name_is(cookies, name, "VISITOR_INFO1_LIVE");
            summary->has_bot_check_bypass = summary->has_bot_check_bypass ||
                cookie_name_is(cookies, name, "GOOGLE_ABUSE_EXEMPTION");
        }
    }
    qsort(domains, domain_count, sizeof(*domains), compare_domain_strings);
    for (index = 0U; index < domain_count; ++index) {
        if (index == 0U || strcmp(domains[index - 1U], domains[index]) != 0)
            ++summary->domains_count;
    }
    for (index = 0U; index < domain_count; ++index) free(domains[index]);
    free(domains);
    return true;

failure:
    for (index = 0U; index < domain_count; ++index) free(domains[index]);
    free(domains);
    return false;
}

static bool read_settings_document(vr_db_pool *database,
                                   vr_db_transaction *transaction,
                                   bool in_transaction,
                                   vr_json_document **document,
                                   vr_error *error) {
    static const char query[] =
        "SELECT value_json::text FROM app_settings WHERE key=$1";
    static const char lock_query[] =
        "SELECT value_json::text FROM app_settings WHERE key=$1 FOR UPDATE";
    const char *parameters[1] = {VR_YOUTUBE_SETTING_KEY};
    vr_db_result *result = NULL;
    const char *raw;
    size_t raw_length = 0U;
    bool queried = in_transaction
        ? vr_db_transaction_query(transaction, lock_query, 1, parameters, &result, error)
        : vr_db_query_params(database, query, 1, parameters, &result, error);
    if (!queried) return false;
    if (vr_db_result_rows(result) == 0U) {
        vr_db_result_free(result);
        return vr_json_parse("{}", 2U, 2U, document, error);
    }
    if (vr_db_result_rows(result) != 1U || vr_db_result_is_null(result, 0U, 0U)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube settings query returned an invalid row");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &raw_length);
    if (raw == NULL || raw_length > VR_YOUTUBE_JSON_LIMIT ||
        !vr_json_parse(raw, raw_length, VR_YOUTUBE_JSON_LIMIT, document, error)) {
        vr_db_result_free(result);
        vr_error_set(error, VR_ERROR_INTERNAL, "YouTube settings JSON is unreadable");
        return false;
    }
    vr_db_result_free(result);
    return true;
}

static bool effective_cookie(const vr_json_document *settings,
                             char **cookies, size_t *cookies_length,
                             vr_error *error) {
    const char *encoded = NULL;
    size_t encoded_length = 0U;
    char *plain = NULL;
    size_t plain_length = 0U;
    bool succeeded;
    *cookies = NULL;
    *cookies_length = 0U;
    if (!vr_json_object_string(settings, VR_YOUTUBE_COOKIE_KEY,
                               &encoded, &encoded_length)) return true;
    {
        vr_text_span span;
        if (!text_bounds(encoded, encoded_length, &span, NULL)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "stored credential is not valid UTF-8");
            return false;
        }
        if (span.start == span.end) return true;
    }
    if (!vr_secret_compat_decode(encoded, encoded_length, &plain, &plain_length, error)) {
        return false;
    }
    if (plain == NULL || plain_length == 0U) {
        vr_secret_compat_free(plain, plain_length);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "empty legacy YouTube cookie");
        return false;
    }
    succeeded = normalize_cookies(plain, plain_length, cookies, cookies_length, error);
    vr_secret_compat_free(plain, plain_length);
    if (!succeeded) return false;
    if (*cookies_length == 0U) {
        vr_secret_compat_free(*cookies, *cookies_length);
        *cookies = NULL;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "empty legacy YouTube cookie");
        return false;
    }
    return true;
}

static bool json_bool_or(const vr_json_document *document, const char *key,
                         bool fallback) {
    bool value;
    return vr_json_object_bool(document, key, &value) ? value : fallback;
}

static bool json_i64_or(const vr_json_document *document, const char *key,
                        int64_t fallback, int64_t *value) {
    int64_t parsed;
    if (!vr_json_object_i64(document, key, &parsed)) {
        *value = fallback;
        return false;
    }
    *value = parsed;
    return true;
}

static bool parse_digits(const char *text, size_t start, size_t count, int *value) {
    size_t index;
    int result = 0;
    for (index = 0U; index < count; ++index) {
        const char byte = text[start + index];
        if (byte < '0' || byte > '9') return false;
        result = result * 10 + (byte - '0');
    }
    *value = result;
    return true;
}

static bool rfc3339_is_future(const char *text, size_t length) {
    struct tm fields;
    struct tm expected;
    struct tm check;
    time_t timestamp;
    time_t now;
    int year;
    int month;
    int day;
    int hour;
    int minute;
    int second;
    int offset_seconds = 0;
    size_t cursor = 19U;
    if (length < 20U || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' ||
        !parse_digits(text, 0U, 4U, &year) || !parse_digits(text, 5U, 2U, &month) ||
        !parse_digits(text, 8U, 2U, &day) || !parse_digits(text, 11U, 2U, &hour) ||
        !parse_digits(text, 14U, 2U, &minute) || !parse_digits(text, 17U, 2U, &second)) return false;
    if (cursor < length && text[cursor] == '.') {
        ++cursor;
        if (cursor >= length || text[cursor] < '0' || text[cursor] > '9') return false;
        while (cursor < length && text[cursor] >= '0' && text[cursor] <= '9') ++cursor;
    }
    if (cursor >= length) return false;
    if (text[cursor] == 'Z') {
        if (cursor + 1U != length) return false;
    } else if (text[cursor] == '+' || text[cursor] == '-') {
        int offset_hour;
        int offset_minute;
        if (cursor + 6U != length || text[cursor + 3U] != ':' ||
            !parse_digits(text, cursor + 1U, 2U, &offset_hour) ||
            !parse_digits(text, cursor + 4U, 2U, &offset_minute) ||
            offset_hour > 23 || offset_minute > 59) return false;
        offset_seconds = (offset_hour * 3600 + offset_minute * 60) *
                         (text[cursor] == '+' ? 1 : -1);
    } else {
        return false;
    }
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
        minute > 59 || second > 60) return false;
    memset(&fields, 0, sizeof(fields));
    fields.tm_year = year - 1900;
    fields.tm_mon = month - 1;
    fields.tm_mday = day;
    fields.tm_hour = hour;
    fields.tm_min = minute;
    fields.tm_sec = second;
    expected = fields;
    timestamp = timegm(&fields);
    if (gmtime_r(&timestamp, &check) == NULL || check.tm_year != expected.tm_year ||
        check.tm_mon != expected.tm_mon || check.tm_mday != expected.tm_mday ||
        check.tm_hour != expected.tm_hour || check.tm_min != expected.tm_min ||
        check.tm_sec != expected.tm_sec) return false;
    timestamp -= (time_t)offset_seconds;
    now = time(NULL);
    return timestamp > now;
}

static bool set_history_string(vr_json_document *output,
                               const vr_json_document *stored,
                               const char *key, vr_error *error) {
    const char *value = NULL;
    size_t value_length = 0U;
    vr_text_span span;
    if (!vr_json_object_string(stored, key, &value, &value_length) ||
        !text_bounds(value, value_length, &span, NULL) || span.start == span.end) {
        return vr_json_object_set_null(output, key, error);
    }
    return vr_json_object_set_string(output, key, value + span.start,
                                     span.end - span.start, error);
}

static bool set_history_array(vr_json_document *output,
                              const vr_json_document *stored,
                              const char *key, size_t max_items,
                              size_t max_characters, vr_error *error) {
    const char **values = NULL;
    size_t *lengths = NULL;
    char **owned = NULL;
    size_t count = 0U;
    size_t source_count = 0U;
    size_t index;
    bool succeeded;
    if (!vr_json_object_array_size(stored, key, &source_count)) source_count = 0U;
    values = calloc(max_items == 0U ? 1U : max_items, sizeof(*values));
    lengths = calloc(max_items == 0U ? 1U : max_items, sizeof(*lengths));
    owned = calloc(max_items == 0U ? 1U : max_items, sizeof(*owned));
    if (values == NULL || lengths == NULL || owned == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize YouTube history array");
        free(values);
        free(lengths);
        free(owned);
        return false;
    }
    for (index = 0U; index < source_count && count < max_items; ++index) {
        const char *raw = NULL;
        size_t raw_length = 0U;
        size_t prefix_length = 0U;
        vr_text_span span;
        if (!vr_json_object_array_string(stored, key, index, &raw, &raw_length) ||
            !text_bounds(raw, raw_length, &span, NULL) || span.start == span.end) continue;
        if (!utf8_prefix_length(raw + span.start, span.end - span.start,
                                max_characters, &prefix_length)) continue;
        owned[count] = malloc(prefix_length + 1U);
        if (owned[count] == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to normalize YouTube history array");
            goto failure;
        }
        memcpy(owned[count], raw + span.start, prefix_length);
        owned[count][prefix_length] = '\0';
        values[count] = owned[count];
        lengths[count] = prefix_length;
        ++count;
    }
    succeeded = vr_json_object_set_string_array(output, key, values, lengths, count, error);
    for (index = 0U; index < count; ++index) free(owned[index]);
    free(values);
    free(lengths);
    free(owned);
    return succeeded;

failure:
    for (index = 0U; index < count; ++index) free(owned[index]);
    free(values);
    free(lengths);
    free(owned);
    return false;
}

static void cookie_file_status(const vr_config *config,
                               bool *configured, bool *exists) {
    const char *raw = config->youtube_cookie_file;
    vr_text_span span;
    char *path;
    struct stat status;
    *configured = false;
    *exists = false;
    if (raw == NULL || !text_bounds(raw, strlen(raw), &span, NULL) ||
        span.start == span.end) return;
    *configured = true;
    path = malloc(span.end - span.start + 1U);
    if (path == NULL) return;
    memcpy(path, raw + span.start, span.end - span.start);
    path[span.end - span.start] = '\0';
    *exists = stat(path, &status) == 0 && S_ISREG(status.st_mode);
    free(path);
}

static bool build_snapshot(const vr_json_document *stored, const vr_config *config,
                           char **json, size_t *json_length, vr_error *error) {
    static const char empty_object[] = "{}";
    vr_json_document *output = NULL;
    char *proxy = NULL;
    size_t proxy_length = 0U;
    const char *proxy_source = "";
    size_t proxy_source_length = 0U;
    const char *cookie_updated = NULL;
    size_t cookie_updated_length = 0U;
    char *cookies = NULL;
    size_t cookies_length = 0U;
    vr_cookie_summary summary;
    bool cookies_enabled;
    bool cookie_file_configured;
    bool cookie_file_exists;
    bool parallel_enabled;
    bool compatibility_enabled;
    bool home_scan_running = false;
    bool home_scan_enabled;
    bool home_scan_long_only;
    uint64_t connections = 8U;
    int64_t interval = 60;
    int64_t scan_limit = 10;
    int64_t min_duration = 180;
    int64_t counts[11];
    static const char *const count_keys[] = {
        "home_scan_last_discovered_count", "home_scan_last_started_count",
        "home_scan_last_skipped_duplicates", "home_scan_last_failed_count",
        "home_scan_last_candidate_count", "home_scan_last_explicit_shorts_count",
        "home_scan_last_known_duration_count", "home_scan_last_unknown_duration_count",
        "home_scan_last_below_min_duration_count", "home_scan_last_kept_unknown_duration_count",
        "home_scan_last_eligible_count"
    };
    size_t index;
    bool succeeded = false;

    if (!vr_json_parse(empty_object, sizeof(empty_object) - 1U,
                       sizeof(empty_object) - 1U, &output, error)) return false;
    if (vr_json_object_has(stored, "proxy")) {
        if (!vr_json_object_string(stored, "proxy", &proxy_source, &proxy_source_length)) {
            proxy_source = "";
            proxy_source_length = 0U;
        }
    } else if (config->youtube_proxy != NULL) {
        proxy_source = config->youtube_proxy;
        proxy_source_length = strlen(config->youtube_proxy);
    }
    if (!normalize_proxy(proxy_source, proxy_source_length, &proxy,
                         &proxy_length, error)) goto done;
    if (!effective_cookie(stored, &cookies, &cookies_length, error) ||
        !summarize_cookies(cookies == NULL ? "" : cookies,
                           cookies == NULL ? 0U : cookies_length, &summary, error)) goto done;
    cookies_enabled = json_bool_or(stored, "cookies_enabled", cookies != NULL);
    compatibility_enabled = json_bool_or(stored, "compatibility_mode_enabled", false);
    parallel_enabled = json_bool_or(stored, "parallel_download_enabled", true);
    if (vr_json_object_u64(stored, "parallel_download_connections", &connections)) {
        if (connections < 1U || connections > 16U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "parallel download connections must be 1-16");
            goto done;
        }
    } else {
        connections = 8U;
    }
    home_scan_enabled = json_bool_or(stored, "home_scan_enabled", false);
    home_scan_long_only = json_bool_or(stored, "home_scan_long_videos_only", false);
    (void)json_i64_or(stored, "home_scan_interval_minutes", 60, &interval);
    if (interval < 1) interval = 1;
    if (interval > 1440) interval = 1440;
    (void)json_i64_or(stored, "home_scan_limit", 10, &scan_limit);
    if (scan_limit < 1) scan_limit = 1;
    if (scan_limit > 100) scan_limit = 100;
    (void)json_i64_or(stored, "home_scan_min_duration_seconds", 180, &min_duration);
    if (min_duration < 0) min_duration = 0;
    if (min_duration > 86400) min_duration = 86400;
    {
        const char *lock_until = NULL;
        size_t lock_until_length = 0U;
        if (vr_json_object_string(stored, "home_scan_lock_until",
                                  &lock_until, &lock_until_length))
            home_scan_running = rfc3339_is_future(lock_until, lock_until_length);
    }
    for (index = 0U; index < sizeof(count_keys) / sizeof(count_keys[0]); ++index) {
        counts[index] = 0;
        (void)vr_json_object_i64(stored, count_keys[index], &counts[index]);
        if (counts[index] < 0) counts[index] = 0;
    }
    cookie_file_status(config, &cookie_file_configured, &cookie_file_exists);
    if (!vr_json_object_set_string(output, "proxy", proxy, proxy_length, error) ||
        !vr_json_object_set_bool(output, "cookies_set", cookies != NULL, error) ||
        !vr_json_object_set_bool(output, "cookies_enabled", cookies_enabled, error) ||
        !vr_json_object_set_bool(output, "compatibility_mode_enabled", compatibility_enabled, error) ||
        !vr_json_object_set_bool(output, "parallel_download_enabled", parallel_enabled, error) ||
        !vr_json_object_set_i64(output, "parallel_download_connections", (int64_t)connections, error) ||
        !vr_json_object_set_bool(output, "cookies_has_auth", summary.has_auth, error) ||
        !vr_json_object_set_bool(output, "cookies_has_visitor_info", summary.has_visitor_info, error) ||
        !vr_json_object_set_bool(output, "cookies_has_bot_check_bypass", summary.has_bot_check_bypass, error) ||
        !vr_json_object_set_i64(output, "cookies_count", (int64_t)summary.count, error) ||
        !vr_json_object_set_i64(output, "cookies_domains_count", (int64_t)summary.domains_count, error) ||
        !vr_json_object_set_bool(output, "cookie_file_configured", cookie_file_configured, error) ||
        !vr_json_object_set_bool(output, "cookie_file_exists", cookie_file_exists, error) ||
        !vr_json_object_set_bool(output, "home_scan_enabled", home_scan_enabled, error) ||
        !vr_json_object_set_i64(output, "home_scan_interval_minutes", interval, error) ||
        !vr_json_object_set_i64(output, "home_scan_limit", scan_limit, error) ||
        !vr_json_object_set_bool(output, "home_scan_long_videos_only", home_scan_long_only, error) ||
        !vr_json_object_set_i64(output, "home_scan_min_duration_seconds", min_duration, error) ||
        !vr_json_object_set_bool(output, "home_scan_running", home_scan_running, error)) goto done;
    if (vr_json_object_string(stored, "cookies_updated_at",
                              &cookie_updated, &cookie_updated_length)) {
        if (!vr_json_object_set_string(output, "cookies_updated_at", cookie_updated,
                                       cookie_updated_length, error)) goto done;
    } else if (!vr_json_object_set_null(output, "cookies_updated_at", error)) {
        goto done;
    }
    if (!set_history_string(output, stored, "home_scan_last_started_at", error) ||
        !set_history_string(output, stored, "home_scan_last_finished_at", error)) goto done;
    for (index = 0U; index < sizeof(count_keys) / sizeof(count_keys[0]); ++index) {
        if (!vr_json_object_set_i64(output, count_keys[index], counts[index], error)) goto done;
    }
    if (!set_history_string(output, stored, "home_scan_last_error", error) ||
        !set_history_array(output, stored, "home_scan_last_log_lines", 40U, 240U, error) ||
        !set_history_array(output, stored, "home_scan_last_sample_urls", 10U, 2048U, error) ||
        !vr_json_write(output, json, json_length, error)) goto done;
    succeeded = true;

done:
    free(proxy);
    vr_secret_compat_free(cookies, cookies_length);
    vr_json_document_free(output);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

static bool now_rfc3339(char output[64], size_t *length) {
    struct timespec now;
    struct tm utc;
    char base[32];
    char fraction[10];
    size_t fraction_length = 9U;
    size_t offset = 0U;
    size_t index;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0 ||
        gmtime_r(&now.tv_sec, &utc) == NULL ||
        strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &utc) == 0U) return false;
    (void)snprintf(fraction, sizeof(fraction), "%09ld", now.tv_nsec);
    while (fraction_length > 0U && fraction[fraction_length - 1U] == '0') --fraction_length;
    index = (size_t)snprintf(output, 64U, "%s", base);
    if (index >= 64U) return false;
    offset = index;
    if (fraction_length > 0U) {
        if (offset + fraction_length + 1U + 6U >= 64U) return false;
        output[offset++] = '.';
        memcpy(output + offset, fraction, fraction_length);
        offset += fraction_length;
    }
    if (offset + 6U >= 64U) return false;
    memcpy(output + offset, "+00:00", 6U);
    offset += 6U;
    output[offset] = '\0';
    *length = offset;
    return true;
}

static bool update_boolean_field(vr_json_document *settings,
                                 const vr_json_document *input,
                                 const char *key, vr_error *error) {
    bool value;
    if (!vr_json_object_has(input, key) || vr_json_object_is_null(input, key)) return true;
    if (!vr_json_object_bool(input, key, &value)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be boolean", key);
        return false;
    }
    return vr_json_object_set_bool(settings, key, value, error);
}

static bool update_i64_field(vr_json_document *settings,
                             const vr_json_document *input,
                             const char *key, int64_t minimum,
                             int64_t maximum, bool clamp,
                             const char *error_name, vr_error *error) {
    int64_t value;
    char message[128];
    if (!vr_json_object_has(input, key) || vr_json_object_is_null(input, key)) return true;
    if (!vr_json_object_i64(input, key, &value)) {
        (void)snprintf(message, sizeof(message), "%s must be integer", error_name);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s", message);
        return false;
    }
    if (clamp) {
        if (value < minimum) value = minimum;
        if (value > maximum) value = maximum;
    } else if (value < minimum || value > maximum) {
        (void)snprintf(message, sizeof(message), "%s must be between %lld and %lld",
                       error_name, (long long)minimum, (long long)maximum);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s", message);
        return false;
    }
    return vr_json_object_set_i64(settings, key, value, error);
}

static bool set_secret_field(vr_json_document *settings,
                             const char *value, size_t value_length,
                             vr_error *error) {
    char *encoded = NULL;
    size_t encoded_length = 0U;
    bool succeeded;
    if (!vr_secret_compat_encode(value, value_length, &encoded,
                                 &encoded_length, error)) return false;
    succeeded = vr_json_object_set_string(settings, VR_YOUTUBE_COOKIE_KEY,
                                          encoded, encoded_length, error);
    vr_secret_compat_free(encoded, encoded_length);
    return succeeded;
}

bool vr_settings_youtube_json(vr_db_pool *database, const vr_config *config,
                              char **json, size_t *json_length,
                              vr_error *error) {
    vr_json_document *stored = NULL;
    bool succeeded;
    if (database == NULL || config == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube settings query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);
    if (!read_settings_document(database, NULL, false, &stored, error)) return false;
    succeeded = build_snapshot(stored, config, json, json_length, error);
    vr_json_document_free(stored);
    return succeeded;
}

bool vr_settings_youtube_update_json(vr_db_pool *database, const vr_config *config,
                                     const char *body, size_t body_length,
                                     char **json, size_t *json_length,
                                     vr_error *error) {
    static const char lock_query[] =
        "SELECT pg_advisory_xact_lock(hashtextextended('vr2.youtube.settings',0))";
    static const char persist_query[] =
        "INSERT INTO app_settings(key,value_json,version) VALUES($1,$2::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=$2::jsonb,"
        " version=app_settings.version+1,updated_at=now()";
    static const char *const allowed_keys[] = {
        "proxy", "cookies_txt", "cookies_enabled", "parallel_download_enabled",
        "parallel_download_connections", "compatibility_mode_enabled",
        "home_scan_enabled", "home_scan_interval_minutes", "home_scan_limit",
        "home_scan_long_videos_only", "home_scan_min_duration_seconds"
    };
    static const char *const boolean_keys[] = {
        "cookies_enabled", "compatibility_mode_enabled", "parallel_download_enabled",
        "home_scan_enabled", "home_scan_long_videos_only"
    };
    vr_json_document *input = NULL;
    vr_json_document *stored = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *cookie_input = NULL;
    size_t cookie_input_length = 0U;
    char *old_cookie = NULL;
    size_t old_cookie_length = 0U;
    char *normalized_cookie = NULL;
    size_t normalized_cookie_length = 0U;
    char *serialized = NULL;
    size_t serialized_length = 0U;
    const char *parameters[2];
    size_t index;
    bool cookies_txt_is_string = false;
    bool transaction_active = false;
    bool succeeded = false;
    bool cookie_changed = false;
    bool cookie_cleared = false;
    bool cookie_enabled_requested = false;
    bool cookie_enable_requested_value = false;
    bool is_object;

    if (database == NULL || config == NULL || json == NULL || json_length == NULL ||
        (body == NULL && body_length != 0U)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube settings update");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    vr_error_clear(error);
    if (!vr_json_parse(body, body_length, 2U * 1024U * 1024U, &input, error)) goto done;
    if (!vr_json_root_is_object(input)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube settings must be a JSON object");
        goto done;
    }
    if (!vr_json_object_has_only_keys(input, allowed_keys,
                                      sizeof(allowed_keys) / sizeof(allowed_keys[0]))) {
        const vr_json_value root = vr_json_root_value(input);
        const size_t count = vr_json_value_size(input, root);
        const char *unknown = NULL;
        if (count > 12U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "too many YouTube setting fields");
            goto done;
        }
        /* serde_json::Value visits keys in lexical order. Keep a bounded
         * fallback for keys that cannot be represented in vr_error. */
        for (size_t i = 0; i < count; ++i) {
            const char *key;
            size_t length;
            vr_json_value value;
            if (!vr_json_object_entry_at(input, root, i, &key, &length, &value) ||
                memchr(key, '\0', length)) continue;
            size_t j = 0;
            while (j < sizeof(allowed_keys) / sizeof(allowed_keys[0]) &&
                   strcmp(key, allowed_keys[j]) != 0) ++j;
            if (j == sizeof(allowed_keys) / sizeof(allowed_keys[0]) &&
                (!unknown || strcmp(key, unknown) < 0)) unknown = key;
        }
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube setting %s is not migrated yet",
                     unknown && strlen(unknown) <= 200U ? unknown : "key");
        goto done;
    }
    cookies_txt_is_string = vr_json_object_string(input, "cookies_txt",
                                                   &cookie_input, &cookie_input_length);
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    transaction_active = true;
    if (!vr_db_transaction_query(transaction, lock_query, 0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!read_settings_document(database, transaction, true, &stored, error)) goto done;
    is_object = vr_json_root_is_object(stored);
    if (!is_object) {
        vr_json_document_free(stored);
        stored = NULL;
        if (!vr_json_parse("{}", 2U, 2U, &stored, error)) goto done;
    }
    if (!cookies_txt_is_string && !effective_cookie(stored, &old_cookie,
                                                    &old_cookie_length, error)) goto done;

    for (index = 0U; index < sizeof(boolean_keys) / sizeof(boolean_keys[0]); ++index) {
        if (strcmp(boolean_keys[index], "cookies_enabled") == 0 &&
            vr_json_object_has(input, "cookies_enabled") &&
            !vr_json_object_is_null(input, "cookies_enabled")) {
            if (!vr_json_object_bool(input, "cookies_enabled", &cookie_enable_requested_value)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies_enabled must be boolean");
                goto done;
            }
            cookie_enabled_requested = true;
        }
        if (!update_boolean_field(stored, input, boolean_keys[index], error)) goto done;
    }
    if (vr_json_object_has(input, "proxy") &&
        !vr_json_object_is_null(input, "proxy")) {
        const char *raw_proxy = NULL;
        size_t raw_proxy_length = 0U;
        char *normalized_proxy = NULL;
        size_t normalized_proxy_length = 0U;
        if (!vr_json_object_string(input, "proxy", &raw_proxy, &raw_proxy_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "proxy must be a string");
            goto done;
        }
        if (!normalize_proxy(raw_proxy, raw_proxy_length, &normalized_proxy,
                             &normalized_proxy_length, error)) goto done;
        if (!vr_json_object_set_string(stored, "proxy", normalized_proxy,
                                       normalized_proxy_length, error)) {
            free(normalized_proxy);
            goto done;
        }
        free(normalized_proxy);
    }
    if (vr_json_object_has(input, "parallel_download_connections") &&
        !vr_json_object_is_null(input, "parallel_download_connections")) {
        uint64_t connections;
        if (!vr_json_object_u64(input, "parallel_download_connections", &connections)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "parallel connections must be integer");
            goto done;
        }
        if (connections < 1U || connections > 16U) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "parallel connections must be 1-16");
            goto done;
        }
        if (!vr_json_object_set_i64(stored, "parallel_download_connections",
                                    (int64_t)connections, error)) goto done;
    }
    if (!update_i64_field(stored, input, "home_scan_interval_minutes", 1, 1440,
                          true, "home_scan_interval_minutes", error) ||
        !update_i64_field(stored, input, "home_scan_limit", 1, 100,
                          true, "home_scan_limit", error) ||
        !update_i64_field(stored, input, "home_scan_min_duration_seconds", 0, 86400,
                          true, "home_scan_min_duration_seconds", error)) goto done;

    if (vr_json_object_has(input, "cookies_txt") &&
        !vr_json_object_is_null(input, "cookies_txt")) {
        vr_text_span raw_span;
        static const char bom[] = "\xEF\xBB\xBF";
        while (cookie_input_length >= sizeof(bom) - 1U &&
               memcmp(cookie_input, bom, sizeof(bom) - 1U) == 0) {
            cookie_input += sizeof(bom) - 1U;
            cookie_input_length -= sizeof(bom) - 1U;
        }
        if (!cookies_txt_is_string) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies_txt must be a string");
            goto done;
        }
        if (!text_bounds(cookie_input, cookie_input_length, &raw_span, NULL)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cookies.txt is not valid UTF-8");
            goto done;
        }
        const bool cookie_text_blank = raw_span.start == raw_span.end;
        cookie_changed = true;
        if (cookie_text_blank) {
            if (!vr_json_object_remove(stored, VR_YOUTUBE_COOKIE_KEY, error) ||
                !vr_json_object_set_bool(stored, "cookies_enabled", false, error) ||
                !vr_json_object_remove(stored, "cookies_updated_at", error)) goto done;
            cookie_cleared = true;
        } else {
            char stamp[64];
            size_t stamp_length = 0U;
            if (!normalize_cookies(cookie_input, cookie_input_length,
                                   &normalized_cookie, &normalized_cookie_length, error)) goto done;
            if (!now_rfc3339(stamp, &stamp_length)) {
                vr_error_set(error, VR_ERROR_INTERNAL, "unable to create cookie timestamp");
                goto done;
            }
            if (!set_secret_field(stored, normalized_cookie, normalized_cookie_length, error) ||
                !vr_json_object_set_string(stored, "cookies_updated_at", stamp,
                                           stamp_length, error)) goto done;
            if (!vr_json_object_has(input, "cookies_enabled") &&
                !vr_json_object_set_bool(stored, "cookies_enabled", true, error)) goto done;
        }
    }
    if (cookie_enabled_requested && cookie_enable_requested_value &&
        (cookie_changed ? cookie_cleared : old_cookie == NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "cookies_txt is not set; paste cookies.txt first");
        goto done;
    }
    if (!build_snapshot(stored, config, json, json_length, error)) goto done;
    if (!cookie_changed && cookie_enabled_requested && cookie_enable_requested_value &&
        old_cookie != NULL && !set_secret_field(stored, old_cookie, old_cookie_length, error)) goto done;
    if (!vr_json_write(stored, &serialized, &serialized_length, error)) goto done;
    parameters[0] = VR_YOUTUBE_SETTING_KEY;
    parameters[1] = serialized;
    if (!vr_db_transaction_query(transaction, persist_query, 2, parameters,
                                 &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_commit(transaction, error)) {
        transaction = NULL;
        transaction_active = false;
        goto done;
    }
    transaction = NULL;
    transaction_active = false;
    succeeded = true;

done:
    vr_db_result_free(result);
    if (transaction_active) vr_db_transaction_rollback(transaction);
    vr_json_document_free(input);
    vr_json_document_free(stored);
    vr_secret_compat_free(old_cookie, old_cookie_length);
    vr_secret_compat_free(normalized_cookie, normalized_cookie_length);
    if (serialized != NULL) {
        vr_crypto_clear(serialized, serialized_length);
        free(serialized);
    }
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

static bool runtime_proxy_for_test(vr_db_pool *database, const vr_config *config,
                                   char **proxy, size_t *proxy_length,
                                   vr_error *error) {
    vr_json_document *stored = NULL;
    const char *proxy_source = "";
    size_t proxy_source_length = 0U;
    char *cookies = NULL;
    size_t cookies_length = 0U;
    bool cookies_enabled = true;
    uint64_t connections = 8U;
    bool succeeded = false;

    if (!read_settings_document(database, NULL, false, &stored, error)) goto done;
    if (vr_json_object_bool(stored, "cookies_enabled", &cookies_enabled) &&
        !cookies_enabled) {
        /* Rust runtime() deliberately ignores a stored cookie when disabled. */
    } else if (!effective_cookie(stored, &cookies, &cookies_length, error)) {
        goto done;
    }
    if (cookies != NULL) {
        vr_secret_compat_free(cookies, cookies_length);
        cookies = NULL;
        cookies_length = 0U;
    }
    if (vr_json_object_u64(stored, "parallel_download_connections", &connections) &&
        (connections < 1U || connections > 16U)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "parallel download connections must be 1-16");
        goto done;
    }
    if (vr_json_object_has(stored, "proxy")) {
        if (!vr_json_object_string(stored, "proxy", &proxy_source,
                                   &proxy_source_length)) {
            proxy_source = "";
            proxy_source_length = 0U;
        }
    } else if (config->youtube_proxy != NULL) {
        proxy_source = config->youtube_proxy;
        proxy_source_length = strlen(config->youtube_proxy);
    }
    succeeded = normalize_proxy(proxy_source, proxy_source_length,
                                proxy, proxy_length, error);

done:
    vr_secret_compat_free(cookies, cookies_length);
    vr_json_document_free(stored);
    return succeeded;
}

static bool ascii_case_equal(const char *left, const char *right) {
    size_t index;
    if (left == NULL || right == NULL || strlen(left) != strlen(right)) return false;
    for (index = 0U; left[index] != '\0'; ++index) {
        unsigned char a = (unsigned char)left[index];
        unsigned char b = (unsigned char)right[index];
        if (a >= (unsigned char)'A' && a <= (unsigned char)'Z')
            a = (unsigned char)(a + ('a' - 'A'));
        if (b >= (unsigned char)'A' && b <= (unsigned char)'Z')
            b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

static bool validate_test_url(const char *input, size_t input_length,
                              char **url_copy, vr_error *error) {
    CURLU *url = NULL;
    char *copy = NULL;
    char *scheme = NULL;
    char *host = NULL;
    char *user = NULL;
    char *password = NULL;
    char *port = NULL;
    CURLUcode user_status;
    CURLUcode password_status;
    CURLUcode port_status;
    bool parsed;
    bool allowed_host;
    bool allowed_port;
    bool succeeded = false;

    *url_copy = NULL;
    if (memchr(input, '\0', input_length) != NULL ||
        input_length == SIZE_MAX) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proxy test URL");
        return false;
    }
    copy = malloc(input_length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to validate proxy test URL");
        return false;
    }
    memcpy(copy, input, input_length);
    copy[input_length] = '\0';
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to validate proxy test URL");
        goto done;
    }
    parsed = curl_url_set(url, CURLUPART_URL, copy, 0U) == CURLUE_OK &&
             curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) == CURLUE_OK &&
             curl_url_get(url, CURLUPART_HOST, &host, 0U) == CURLUE_OK;
    if (!parsed) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid proxy test URL");
        goto done;
    }
    user_status = curl_url_get(url, CURLUPART_USER, &user, 0U);
    password_status = curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    port_status = curl_url_get(url, CURLUPART_PORT, &port, 0U);
    allowed_host = ascii_case_equal(host, "www.youtube.com") ||
                   ascii_case_equal(host, "youtube.com") ||
                   ascii_case_equal(host, "www.google.com");
    allowed_port = port_status != CURLUE_OK || (port != NULL && strcmp(port, "443") == 0);
    if (!ascii_case_equal(scheme, "https") || !allowed_host ||
        (user_status == CURLUE_OK && user != NULL && user[0] != '\0') ||
        password_status == CURLUE_OK || !allowed_port) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "proxy test must target official YouTube/Google HTTPS host");
        goto done;
    }
    *url_copy = copy;
    copy = NULL;
    succeeded = true;

done:
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(password);
    curl_free(port);
    if (url != NULL) curl_url_cleanup(url);
    free(copy);
    return succeeded;
}

static size_t stop_after_response_headers(char *data, size_t size,
                                          size_t count, void *userdata) {
    (void)data;
    (void)size;
    (void)count;
    (void)userdata;
    /* Rust observes response headers and then drops the unread response body. */
    return 0U;
}

static uint32_t elapsed_milliseconds(const struct timespec *start,
                                     const struct timespec *end) {
    int64_t seconds = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nanoseconds = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;
    uint64_t milliseconds;
    if (seconds < 0) return 0U;
    if (nanoseconds < 0) {
        --seconds;
        nanoseconds += INT64_C(1000000000);
    }
    if (seconds < 0) return 0U;
    if ((uint64_t)seconds > (uint64_t)UINT32_MAX / 1000U) return UINT32_MAX;
    milliseconds = (uint64_t)seconds * 1000U + (uint64_t)nanoseconds / 1000000U;
    return milliseconds > UINT32_MAX ? UINT32_MAX : (uint32_t)milliseconds;
}

static bool set_youtube_curl_option(CURLcode result, vr_error *error) {
    if (result == CURLE_OK) return true;
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube network client is unavailable");
    return false;
}

bool vr_settings_youtube_test_proxy_json(vr_db_pool *database,
                                         const vr_config *config,
                                         const char *body, size_t body_length,
                                         char **json, size_t *json_length,
                                         vr_error *error) {
    static const char default_url[] = "https://www.youtube.com/robots.txt";
    static const char failed_detail[] =
        "proxy connection test failed (details withheld to avoid credentials exposure)";
    vr_json_document *input = NULL;
    vr_json_document *output = NULL;
    const char *url_source = default_url;
    size_t url_source_length = sizeof(default_url) - 1U;
    const char *requested_proxy = NULL;
    size_t requested_proxy_length = 0U;
    char *validated_url = NULL;
    char *runtime_proxy = NULL;
    size_t runtime_proxy_length = 0U;
    char *selected_proxy = NULL;
    size_t selected_proxy_length = 0U;
    bool request_has_proxy;
    CURL *client = NULL;
    long status_code = 0L;
    struct timespec started = {0};
    struct timespec finished = {0};
    uint32_t elapsed = 0U;
    bool has_response;
    bool succeeded = false;
    vr_error_clear(error);

    if (database == NULL || config == NULL || json == NULL || json_length == NULL ||
        (body == NULL && body_length != 0U)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube proxy test request");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!ensure_youtube_curl(error) ||
        !vr_json_parse(body, body_length, 2U * 1024U * 1024U, &input, error)) goto done;
    {
        const char *provided_url = NULL;
        size_t provided_url_length = 0U;
        if (vr_json_object_string(input, "url", &provided_url, &provided_url_length) &&
            provided_url_length != 0U) {
            url_source = provided_url;
            url_source_length = provided_url_length;
        }
    }
    if (!validate_test_url(url_source, url_source_length, &validated_url, error)) goto done;
    if (!runtime_proxy_for_test(database, config, &runtime_proxy,
                                &runtime_proxy_length, error)) goto done;
    request_has_proxy = vr_json_object_has(input, "proxy");
    if (request_has_proxy) {
        if (!vr_json_object_string(input, "proxy", &requested_proxy,
                                   &requested_proxy_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "proxy must be a string");
            goto done;
        }
        if (!normalize_proxy(requested_proxy, requested_proxy_length,
                             &selected_proxy, &selected_proxy_length, error)) goto done;
    } else {
        selected_proxy = runtime_proxy;
        selected_proxy_length = runtime_proxy_length;
        runtime_proxy = NULL;
        runtime_proxy_length = 0U;
    }
    client = curl_easy_init();
    if (client == NULL) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube network client is unavailable");
        goto done;
    }
    if (!set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_URL, validated_url), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_PROTOCOLS_STR, "https"), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_FOLLOWLOCATION, 0L), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_TIMEOUT_MS, 10000L), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT_MS, 10000L), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L), error) ||
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_WRITEFUNCTION,
                                                  stop_after_response_headers), error)) goto done;
    if (selected_proxy != NULL && selected_proxy_length != 0U &&
        !set_youtube_curl_option(curl_easy_setopt(client, CURLOPT_PROXY,
                                                  selected_proxy), error)) goto done;
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    (void)curl_easy_perform(client);
    (void)clock_gettime(CLOCK_MONOTONIC, &finished);
    if (curl_easy_getinfo(client, CURLINFO_RESPONSE_CODE, &status_code) != CURLE_OK)
        status_code = 0L;
    elapsed = elapsed_milliseconds(&started, &finished);
    has_response = status_code > 0L;

    if (!vr_json_parse("{}", 2U, 2U, &output, error) ||
        !vr_json_object_set_bool(output, "ok",
                                 has_response && status_code >= 200L && status_code < 300L,
                                 error) ||
        !vr_json_object_set_string(output, "url", url_source,
                                   url_source_length, error) ||
        !(selected_proxy != NULL && selected_proxy_length != 0U
              ? vr_json_object_set_string(output, "used_proxy", selected_proxy,
                                          selected_proxy_length, error)
              : vr_json_object_set_null(output, "used_proxy", error)) ||
        !(has_response
              ? vr_json_object_set_i64(output, "status_code", (int64_t)status_code, error)
              : vr_json_object_set_null(output, "status_code", error)) ||
        !vr_json_object_set_i64(output, "elapsed_ms", (int64_t)elapsed, error) ||
        !(has_response
              ? vr_json_object_set_null(output, "error", error)
              : vr_json_object_set_string(output, "error", failed_detail,
                                          sizeof(failed_detail) - 1U, error)) ||
        !vr_json_write(output, json, json_length, error)) goto done;
    succeeded = true;
    vr_error_clear(error);

done:
    if (client != NULL) curl_easy_cleanup(client);
    free(validated_url);
    free(runtime_proxy);
    free(selected_proxy);
    vr_json_document_free(input);
    vr_json_document_free(output);
    if (!succeeded) {
        free(*json);
        *json = NULL;
        *json_length = 0U;
    }
    return succeeded;
}

bool vr_settings_youtube_scan_input_json(const vr_config *config,
                                         const char *settings_json,
                                         size_t settings_json_length,
                                         char **cookies, size_t *cookies_length,
                                         char **proxy, size_t *proxy_length,
                                         size_t *limit, bool *long_videos_only,
                                         uint64_t *min_duration_seconds,
                                         vr_error *error) {
    vr_json_document *stored = NULL;
    const char *proxy_source = "";
    size_t proxy_source_length = 0U;
    uint64_t parsed_limit = 10U;
    uint64_t parsed_duration = 180U;
    bool parsed_long_only = false;
    bool succeeded = false;
    if (config == NULL || settings_json == NULL || cookies == NULL ||
        cookies_length == NULL || proxy == NULL || proxy_length == NULL ||
        limit == NULL || long_videos_only == NULL || min_duration_seconds == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube Home scan settings are incomplete");
        return false;
    }
    *cookies = NULL;
    *cookies_length = 0U;
    *proxy = NULL;
    *proxy_length = 0U;
    *limit = 10U;
    *long_videos_only = false;
    *min_duration_seconds = 180U;
    if (!vr_json_parse(settings_json, settings_json_length, VR_YOUTUBE_JSON_LIMIT,
                       &stored, error) || !vr_json_root_is_object(stored)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "YouTube settings JSON is unreadable");
        goto done;
    }
    if (vr_json_object_has(stored, "proxy")) {
        if (!vr_json_object_string(stored, "proxy", &proxy_source,
                                   &proxy_source_length)) {
            proxy_source = "";
            proxy_source_length = 0U;
        }
    } else if (config->youtube_proxy != NULL) {
        proxy_source = config->youtube_proxy;
        proxy_source_length = strlen(config->youtube_proxy);
    }
    if (!normalize_proxy(proxy_source, proxy_source_length,
                         proxy, proxy_length, error) ||
        !effective_cookie(stored, cookies, cookies_length, error)) goto done;
    if (*cookies == NULL || *cookies_length == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "youtube cookies are not configured; save cookies.txt before running Home scan");
        goto done;
    }
    if (vr_json_object_u64(stored, "home_scan_limit", &parsed_limit)) {
        if (parsed_limit < 1U) parsed_limit = 1U;
        if (parsed_limit > 100U) parsed_limit = 100U;
    } else {
        parsed_limit = 10U;
    }
    if (vr_json_object_u64(stored, "home_scan_min_duration_seconds", &parsed_duration) &&
        parsed_duration > 86400U) parsed_duration = 86400U;
    else if (!vr_json_object_u64(stored, "home_scan_min_duration_seconds", &parsed_duration))
        parsed_duration = 180U;
    (void)vr_json_object_bool(stored, "home_scan_long_videos_only", &parsed_long_only);
    *limit = (size_t)parsed_limit;
    *long_videos_only = parsed_long_only;
    *min_duration_seconds = parsed_duration;
    succeeded = true;
    vr_error_clear(error);

done:
    vr_json_document_free(stored);
    if (!succeeded) {
        vr_secret_compat_free(*cookies, *cookies_length);
        *cookies = NULL;
        *cookies_length = 0U;
        free(*proxy);
        *proxy = NULL;
        *proxy_length = 0U;
    }
    return succeeded;
}

static bool runtime_proxy(const vr_config *config, const vr_json_document *stored,
                          char **proxy, size_t *length, vr_error *error) {
    const char *source = "";
    size_t source_length = 0;
    if (vr_json_object_has(stored, "proxy")) {
        if (!vr_json_object_string(stored, "proxy", &source, &source_length)) {
            source = "";
            source_length = 0;
        }
    } else if (config->youtube_proxy != NULL) {
        source = config->youtube_proxy;
        source_length = strlen(source);
    }
    return normalize_proxy(source, source_length, proxy, length, error);
}

bool vr_settings_youtube_rss_proxy(const vr_config *config, vr_db_pool *database,
                                    char **proxy, size_t *proxy_length, vr_error *error) {
    vr_json_document *stored = NULL;
    bool enabled = false;
    bool ok = false;
    if (!config || !database || !proxy || !proxy_length) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube RSS settings inputs are incomplete");
        return false;
    }
    *proxy = NULL;
    *proxy_length = 0;
    if (!read_settings_document(database, NULL, false, &stored, error)) goto done;
    bool explicit_cookie = vr_json_object_bool(stored, "cookies_enabled", &enabled);
    bool compatibility = false;
    bool explicit_compat = vr_json_object_bool(stored, "compatibility_mode_enabled", &compatibility);
    if (enabled || (!explicit_cookie && (vr_json_object_has(stored, "cookies_enabled") ||
        vr_json_object_has(stored, VR_YOUTUBE_COOKIE_KEY))) ||
        compatibility || (!explicit_compat && vr_json_object_has(stored, "compatibility_mode_enabled"))) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "YouTube RSS settings not eligible");
        goto done;
    }
    ok = runtime_proxy(config, stored, proxy, proxy_length, error);
    if (ok) vr_error_clear(error);
done:
    vr_json_document_free(stored);
    return ok;
}

bool vr_settings_youtube_runtime_input_json(const vr_config *config,
                                            vr_db_pool *database,
                                            char **cookies, size_t *cookies_length,
                                            char **proxy, size_t *proxy_length,
                                            bool *cookies_enabled,
                                            bool *compatibility_enabled,
                                            vr_error *error) {
    vr_json_document *stored = NULL;
    bool stored_cookie_enabled = false;
    bool cookie_enabled_is_bool;
    bool succeeded = false;
    if (config == NULL || database == NULL || cookies == NULL ||
        cookies_length == NULL || proxy == NULL || proxy_length == NULL ||
        cookies_enabled == NULL || compatibility_enabled == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube runtime inputs are incomplete");
        return false;
    }
    *cookies = NULL;
    *cookies_length = 0U;
    *proxy = NULL;
    *proxy_length = 0U;
    *cookies_enabled = false;
    *compatibility_enabled = false;
    if (!read_settings_document(database, NULL, false, &stored, error)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "YouTube settings JSON is unreadable");
        goto done;
    }
    if (!runtime_proxy(config, stored, proxy, proxy_length, error))
        goto done;
    cookie_enabled_is_bool = vr_json_object_bool(stored, "cookies_enabled",
                                                 &stored_cookie_enabled);
    if (!(cookie_enabled_is_bool && !stored_cookie_enabled) &&
        !effective_cookie(stored, cookies, cookies_length, error)) goto done;
    *cookies_enabled = cookie_enabled_is_bool ? stored_cookie_enabled : *cookies != NULL;
    *compatibility_enabled = json_bool_or(stored, "compatibility_mode_enabled", false);
    succeeded = true;
    vr_error_clear(error);
done:
    vr_json_document_free(stored);
    if (!succeeded) {
        vr_secret_compat_free(*cookies, *cookies_length);
        *cookies = NULL;
        *cookies_length = 0U;
        free(*proxy);
        *proxy = NULL;
        *proxy_length = 0U;
    }
    return succeeded;
}
