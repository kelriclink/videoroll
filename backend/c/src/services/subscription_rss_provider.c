#define _POSIX_C_SOURCE 200809L
#include "subscription_rss_provider.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/settings_youtube.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

#define RSS_BODY_MAX (2U * 1024U * 1024U)
#define RSS_HEADER_MAX (32U * 1024U)
#define RSS_FIELD_MAX 256U
#define RSS_DEADLINE_MS 8000
#define RSS_CONNECT_MS 3000
#define PROXY_PREFIX "http://127.0.0.1:"

struct vr_subscription_rss_provider { unsigned proxy_port; };

static bool proxy_string(unsigned port, char output[sizeof(PROXY_PREFIX) + 5U]) {
    if (!port || port > 65535) return false;
    return snprintf(output, sizeof(PROXY_PREFIX) + 5U, PROXY_PREFIX "%u", port) > 0;
}

bool vr_subscription_rss_provider_init(vr_subscription_rss_provider **provider,
    const vr_config *config, vr_db_pool *db, unsigned port, vr_error *error) {
    char expected[sizeof(PROXY_PREFIX) + 5U], *proxy = NULL;
    size_t proxy_len = 0;
    if (!error || !provider || *provider || !config || !db || !proxy_string(port, expected)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subscription RSS provider configuration held");
        return false;
    }
    bool ok = vr_settings_youtube_rss_proxy(config, db, &proxy, &proxy_len, error) && proxy &&
        proxy_len == strlen(expected) && !memcmp(proxy, expected, proxy_len);
    free(proxy);
    if (!ok) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "subscription RSS proxy settings held");
        return false;
    }
    vr_subscription_rss_provider *owned = malloc(sizeof(*owned));
    if (!owned) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "subscription RSS provider allocation failed");
        return false;
    }
    owned->proxy_port = port;
    *provider = owned;
    vr_error_clear(error);
    return true;
}

void vr_subscription_rss_provider_free(vr_subscription_rss_provider *provider) { free(provider); }

static bool exact_target(const vr_youtube_subscription_intent *intent, char url[256]) {
    if (!intent || intent->phase != VR_SUB_RSS) return false;
    size_t type_len = strnlen(intent->canonical_type, sizeof(intent->canonical_type));
    const char *parameter = NULL;
    if (type_len == 7 && !memcmp(intent->canonical_type, "channel", 7)) parameter = "channel_id";
    if (type_len == 8 && !memcmp(intent->canonical_type, "playlist", 8)) parameter = "playlist_id";
    if (!parameter) return false;
    size_t n = strnlen(intent->canonical_id, sizeof(intent->canonical_id));
    if (n < 8 || n > 128) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)intent->canonical_id[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) return false;
    }
    int written = snprintf(url, 256, "https://www.youtube.com/feeds/videos.xml?%s=%s",
        parameter, intent->canonical_id);
    return written > 0 && written < 256 &&
        strnlen(intent->derived_url, sizeof(intent->derived_url)) == (size_t)written &&
        !memcmp(url, intent->derived_url, (size_t)written);
}

static int64_t mono_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) || t.tv_sec < 0 || t.tv_sec > INT64_MAX / 1000 - 1) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

typedef struct {
    const atomic_bool *cancel;
    CURL *curl;
    curl_socket_t fd; /* owned by curl */
    const char *url;
    int64_t started, deadline;
    unsigned proxy_port, sockets, status, fields;
    size_t header_bytes, used, length;
    unsigned char *body;
    bool unsafe, have_status, final, have_length, chunked, identity, reject_status, overflow;
} rss_capture;

static bool live(const rss_capture *c) {
    int64_t now = mono_ms();
    return !c->unsafe && (!c->cancel || !atomic_load(c->cancel)) && now >= c->started && now < c->deadline;
}

static bool loopback_peer(const struct sockaddr_in *addr, unsigned port) {
    return addr->sin_family == AF_INET && addr->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
        addr->sin_port == htons((uint16_t)port);
}

static curl_socket_t open_proxy(void *opaque, curlsocktype purpose, struct curl_sockaddr *addr) {
    rss_capture *c = opaque;
    if (!live(c)) return CURL_SOCKET_BAD;
    struct sockaddr_in pin;
    if (c->sockets || purpose != CURLSOCKTYPE_IPCXN || !addr || addr->family != AF_INET ||
        addr->socktype != SOCK_STREAM || (addr->protocol != 0 && addr->protocol != IPPROTO_TCP) ||
        addr->addrlen != sizeof(pin)) goto reject;
    memcpy(&pin, &addr->addr, sizeof(pin));
    if (!loopback_peer(&pin, c->proxy_port)) goto reject;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (fd < 0) goto reject;
    ++c->sockets;
    c->fd = fd;
    return c->fd;
reject:
    c->unsafe = true;
    return CURL_SOCKET_BAD;
}

static size_t bad_header(rss_capture *c) { c->unsafe = true; return 0; }

/* Verify while curl still owns the open connection, before accepting a body
 * or classifying any non-success status as a verified origin response. */
static bool proved_origin(const rss_capture *c) {
    char *ip = NULL, *effective_url = NULL;
    long port = 0, tunnel = 0, status = 0, tls = -1;
    struct sockaddr_in peer = {0};
    socklen_t length = sizeof(peer);
    return c->sockets == 1 && c->fd != CURL_SOCKET_BAD &&
        getpeername(c->fd, (struct sockaddr *)&peer, &length) == 0 &&
        length == sizeof(peer) && loopback_peer(&peer, c->proxy_port) &&
        curl_easy_getinfo(c->curl, CURLINFO_PRIMARY_IP, &ip) == CURLE_OK &&
        ip && !strcmp(ip, "127.0.0.1") &&
        curl_easy_getinfo(c->curl, CURLINFO_PRIMARY_PORT, &port) == CURLE_OK && port == (long)c->proxy_port &&
        curl_easy_getinfo(c->curl, CURLINFO_HTTP_CONNECTCODE, &tunnel) == CURLE_OK && tunnel == 200 &&
        curl_easy_getinfo(c->curl, CURLINFO_EFFECTIVE_URL, &effective_url) == CURLE_OK &&
        effective_url && !strcmp(effective_url, c->url) &&
        curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK && status == (long)c->status &&
        curl_easy_getinfo(c->curl, CURLINFO_SSL_VERIFYRESULT, &tls) == CURLE_OK && tls == 0;
}

static bool field_char(unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || (ch && strchr("!#$%&'*+-.^_`|~", ch));
}

/* Only the final TLS origin HTTP/1.x header is delivered here, not the
 * CONNECT response. Deliberately hold interim responses and trailers. */
static size_t read_header(char *p, size_t size, size_t count, void *opaque) {
    rss_capture *c = opaque;
    if (!live(c)) return 0;
    if (size && count > SIZE_MAX / size) return bad_header(c);
    size_t n = size * count;
    if (c->final || n < 2 || n > RSS_HEADER_MAX - c->header_bytes ||
        p[n - 2] != '\r' || p[n - 1] != '\n' || memchr(p, 0, n)) return bad_header(c);
    c->header_bytes += n;
    const char *end = p + n - 2;
    if (!c->have_status) {
        if (n < 14 || (memcmp(p, "HTTP/1.1 ", 9) && memcmp(p, "HTTP/1.0 ", 9)) ||
            p[9] < '2' || p[9] > '5' || p[10] < '0' || p[10] > '9' ||
            p[11] < '0' || p[11] > '9' || (n > 14 && p[12] != ' ')) return bad_header(c);
        for (const char *i = p + 12; i < end; ++i)
            if ((unsigned char)*i < 32 || (unsigned char)*i == 127) return bad_header(c);
        c->status = (unsigned)(p[9] - '0') * 100U + (unsigned)(p[10] - '0') * 10U + (unsigned)(p[11] - '0');
        c->have_status = true;
        return n;
    }
    if (p == end) {
        bool success = c->status < 300;
        if (c->status == 206 || (success && c->status != 204 && !c->have_length && !c->chunked) ||
            (c->status == 204 && (c->have_length || c->chunked)) || !proved_origin(c))
            return bad_header(c);
        c->final = true;
        c->reject_status = !success;
        return c->reject_status || c->overflow ? 0 : n;
    }
    if (++c->fields > RSS_FIELD_MAX) return bad_header(c);
    const char *colon = p;
    while (colon < end && field_char((unsigned char)*colon)) ++colon;
    if (colon == p || colon == end || *colon != ':') return bad_header(c);
    const char *value = colon + 1;
    for (const char *i = value; i < end; ++i)
        if (((unsigned char)*i < 32 && *i != '\t') || (unsigned char)*i == 127) return bad_header(c);
    while (value != end && (*value == ' ' || *value == '\t')) ++value;
    while (end != value && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (colon - p == 14 && !strncasecmp(p, "Content-Length", 14)) {
        if (c->have_length || c->chunked || value == end) return bad_header(c);
        for (; value < end; ++value) {
            if (*value < '0' || *value > '9') return bad_header(c);
            if (!c->overflow) {
                c->length = c->length * 10U + (unsigned)(*value - '0');
                if (c->length > RSS_BODY_MAX) c->overflow = true;
            }
        }
        c->have_length = true;
    } else if (colon - p == 17 && !strncasecmp(p, "Transfer-Encoding", 17)) {
        if (c->have_length || c->chunked || end - value != 7 || strncasecmp(value, "chunked", 7))
            return bad_header(c);
        c->chunked = true;
    } else if (colon - p == 13 && !strncasecmp(p, "Content-Range", 13)) {
        if (c->status < 300) return bad_header(c);
    } else if (colon - p == 16 && !strncasecmp(p, "Content-Encoding", 16)) {
        if (c->identity || end - value != 8 || strncasecmp(value, "identity", 8)) return bad_header(c);
        c->identity = true;
    }
    return n;
}

static size_t read_body(char *p, size_t size, size_t count, void *opaque) {
    rss_capture *c = opaque;
    if (!live(c)) return 0;
    if ((size && count > SIZE_MAX / size) || !c->final || c->reject_status || c->status == 204)
        return bad_header(c);
    size_t n = size * count;
    if (n > RSS_BODY_MAX - c->used || (c->have_length && n > c->length - c->used)) {
        c->overflow = true;
        return 0;
    }
    if (n) memcpy(c->body + c->used, p, n);
    c->used += n;
    return n;
}

static int progress(void *opaque, curl_off_t a, curl_off_t b, curl_off_t d, curl_off_t f) {
    (void)a; (void)b; (void)d; (void)f;
    return live(opaque) ? 0 : 1;
}

vr_source_provider_outcome vr_subscription_rss_provider_read(const vr_subscription_rss_provider *provider,
    const vr_youtube_subscription_intent *intent, const atomic_bool *cancel,
    vr_source_provider_feed *out, vr_error *error) {
    char url[256], proxy[sizeof(PROXY_PREFIX) + 5U];
    const char *detail = "subscription RSS provider intent held";
    vr_source_provider_outcome result = VR_SOURCE_PROVIDER_HELD;
    CURL *curl = NULL;
    rss_capture c = {.cancel = cancel, .started = mono_ms(), .fd = CURL_SOCKET_BAD, .url = url};
    if (!error || !out || out->items || out->count || !provider ||
        !proxy_string(provider->proxy_port, proxy) || !exact_target(intent, url) ||
        c.started < 0 || c.started > INT64_MAX - RSS_DEADLINE_MS) goto done;
    c.proxy_port = provider->proxy_port;
    c.deadline = c.started + RSS_DEADLINE_MS;
    detail = "subscription RSS transport configuration held";
    if (!live(&c) || !vr_curl_runtime_init(error) || !(curl = curl_easy_init())) goto done;
    c.curl = curl;
    c.body = malloc(RSS_BODY_MAX);
    if (!c.body) { result = VR_SOURCE_PROVIDER_INTERNAL; goto done; }
    static const char ua[] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
#define OPT(k, v) do { if (curl_easy_setopt(curl, k, v) != CURLE_OK) goto done; } while (0)
    OPT(CURLOPT_URL, url); OPT(CURLOPT_HTTPGET, 1L);
    OPT(CURLOPT_PROTOCOLS_STR, "https"); OPT(CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    OPT(CURLOPT_FOLLOWLOCATION, 0L); OPT(CURLOPT_HTTP09_ALLOWED, 0L);
    OPT(CURLOPT_REDIR_PROTOCOLS_STR, "https");
    OPT(CURLOPT_PROXY, proxy); OPT(CURLOPT_NOPROXY, ""); OPT(CURLOPT_PRE_PROXY, "");
    OPT(CURLOPT_PROXYTYPE, (long)CURLPROXY_HTTP); OPT(CURLOPT_HTTPPROXYTUNNEL, 1L);
    OPT(CURLOPT_HEADEROPT, (long)CURLHEADER_SEPARATE); OPT(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    OPT(CURLOPT_HTTPAUTH, (long)CURLAUTH_NONE); OPT(CURLOPT_PROXYAUTH, (long)CURLAUTH_NONE);
    OPT(CURLOPT_NETRC, (long)CURL_NETRC_IGNORED); OPT(CURLOPT_USERAGENT, ua);
    OPT(CURLOPT_SSL_VERIFYPEER, 1L); OPT(CURLOPT_SSL_VERIFYHOST, 2L);
    OPT(CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    OPT(CURLOPT_ACCEPT_ENCODING, "identity"); OPT(CURLOPT_HTTP_CONTENT_DECODING, 0L);
    OPT(CURLOPT_NOSIGNAL, 1L); OPT(CURLOPT_FRESH_CONNECT, 1L); OPT(CURLOPT_FORBID_REUSE, 1L);
    OPT(CURLOPT_OPENSOCKETFUNCTION, open_proxy); OPT(CURLOPT_OPENSOCKETDATA, &c);
    OPT(CURLOPT_HEADERFUNCTION, read_header); OPT(CURLOPT_HEADERDATA, &c);
    OPT(CURLOPT_WRITEFUNCTION, read_body); OPT(CURLOPT_WRITEDATA, &c);
    OPT(CURLOPT_NOPROGRESS, 0L); OPT(CURLOPT_XFERINFOFUNCTION, progress); OPT(CURLOPT_XFERINFODATA, &c);
    int64_t now = mono_ms();
    if (now < c.started || now >= c.deadline) goto done;
    long left = (long)(c.deadline - now);
    OPT(CURLOPT_CONNECTTIMEOUT_MS, left < RSS_CONNECT_MS ? left : (long)RSS_CONNECT_MS);
    OPT(CURLOPT_TIMEOUT_MS, left);
#undef OPT
    detail = "subscription RSS transport or response held";
    if (!live(&c)) goto done;
    CURLcode rc = curl_easy_perform(curl);
    if (!live(&c) || c.overflow || !c.final) goto done;
    if (rc == CURLE_WRITE_ERROR && c.reject_status && c.status >= 400) {
        /* Only a verified origin status is a known failure. Proxy, network,
         * redirects, framing, timeouts, limit and TLS errors explicitly hold. */
        result = VR_SOURCE_PROVIDER_FAILED;
        detail = "subscription RSS origin rejected feed";
        goto done;
    }
    if (rc != CURLE_OK || c.reject_status ||
        (c.have_length && c.used != c.length)) goto done;
    curl_easy_cleanup(curl);
    curl = NULL;
    const vr_source_provider_delivery delivery = {
        .kind = VR_SOURCE_PROVIDER_RSS, .transfer_completed = true, .http_status = c.status,
        .body = c.body, .body_length = c.used
    };
    result = vr_source_provider_decode(&delivery, NULL, cancel, out, &detail);
    if (!live(&c)) {
        vr_source_provider_feed_clear(out);
        result = VR_SOURCE_PROVIDER_HELD;
        detail = "subscription RSS receipt expired or cancelled";
    }
done:
    if (curl) curl_easy_cleanup(curl);
    free(c.body);
    if (result == VR_SOURCE_PROVIDER_OK) vr_error_clear(error);
    else vr_error_set(error, result == VR_SOURCE_PROVIDER_INTERNAL ? VR_ERROR_INTERNAL : VR_ERROR_UNAVAILABLE,
        "%s", detail ? detail : "subscription RSS response held");
    return result;
}
