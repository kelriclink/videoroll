/* Included by server.c after its response and body helpers. Desktop
 * issuance is browser-facing. Authorization belongs to the private proxy. */
#include "videoroll/desktop_grants.h"

#define VR_DESKTOP_COOKIE_FIELDS 128U
#define VR_DESKTOP_COOKIE_BUFFER 8193U

typedef struct {
    char bytes[VR_DESKTOP_COOKIE_BUFFER];
    vr_desktop_span fields[VR_DESKTOP_COOKIE_FIELDS];
    size_t count;
} vr_desktop_http_cookies;

static bool desktop_http_header_value(const char *field, size_t length) {
    if (field[length] != '\0') return false;
    for (size_t i = 0U; i < length; ++i) {
        const unsigned char c = (unsigned char)field[i];
        if ((c < 32U && c != '\t') || c == 127U) return false;
    }
    return true;
}

static bool desktop_http_cookie_fields(struct lws *wsi, vr_desktop_http_cookies *cookies) {
    const enum lws_token_indexes header = WSI_TOKEN_HTTP_COOKIE;
    const int total = lws_hdr_total_length(wsi, header);
    if (total <= 0 || (size_t)total >= sizeof(cookies->bytes)) return false;
    size_t used = 0U;
    for (int i = 0; i <= (int)VR_DESKTOP_COOKIE_FIELDS; ++i) {
        const int length = lws_hdr_fragment_length(wsi, header, i);
        char *field = cookies->bytes + used;
        const size_t space = sizeof(cookies->bytes) - used;
        if (length < 0 || (size_t)length >= space) return false;
        const int got = lws_hdr_copy_fragment(wsi, field, (int)space, header, i);
        if (got < 0) return length == 0 && cookies->count > 0U;
        if (got != length || !desktop_http_header_value(field, (size_t)length) ||
            cookies->count >= VR_DESKTOP_COOKIE_FIELDS) return false;
        cookies->fields[cookies->count++] = (vr_desktop_span){field, (size_t)length};
        used += (size_t)length + 1U;
    }
    return false;
}

static bool desktop_grant_path(const vr_http_session *session) {
    return strcmp(session->path, "/api/v1/desktop/grants") == 0;
}

/* Browser requests have no trusted proxy scope. Match Rust's Cookie-first
 * denial without ever taking X-Original-URI or grant headers from TCP. Only
 * desktop_authorizer_dispatch may authorize and consume a reconnect. */
static bool desktop_cookie_authorized(struct lws *wsi, const vr_http_context *context) {
    vr_desktop_http_cookies cookies = {0};
    const bool authorized = desktop_http_cookie_fields(wsi, &cookies) &&
        vr_desktop_grants_v1_preflight(context->database, context->config->legacy_internal_secret,
            cookies.fields, cookies.count) == 200U;
    vr_crypto_clear(&cookies, sizeof(cookies));
    return authorized;
}

static int desktop_public_authorize(struct lws *wsi, vr_http_session *session,
                                    const vr_http_context *context) {
    session->desktop_grant_request = true;
    if (strcmp(session->method, "GET") && strcmp(session->method, "HEAD"))
        return queue_response_with_type_allow(wsi, session, 405U, "", NULL, NULL, NULL, "GET,HEAD");
    return desktop_cookie_authorized(wsi, context)
        ? queue_render_management_detail(wsi, session, 403U, "forbidden: desktop path is not authorized")
        : queue_render_management_detail(wsi, session, 401U, "not authorized");
}

static unsigned desktop_grant_length(struct lws *wsi, size_t *expected) {
    const enum lws_token_indexes cl = WSI_TOKEN_HTTP_CONTENT_LENGTH;
    const enum lws_token_indexes te = WSI_TOKEN_HTTP_TRANSFER_ENCODING;
    char value[32], extra[1];
    *expected = 0U;
    if (lws_hdr_total_length(wsi, te) != 0 ||
        lws_hdr_copy_fragment(wsi, extra, (int)sizeof(extra), te, 0) >= 0) return 400U;
    const int n = lws_hdr_total_length(wsi, cl);
    if (n <= 0)
        return n == 0 && lws_hdr_copy_fragment(wsi, extra, (int)sizeof(extra), cl, 0) < 0
            ? 200U : 400U;
    if ((size_t)n >= sizeof(value) || lws_hdr_fragment_length(wsi, cl, 1) > 0 ||
        lws_hdr_copy_fragment(wsi, extra, (int)sizeof(extra), cl, 1) >= 0 ||
        lws_hdr_copy_fragment(wsi, value, (int)sizeof(value), cl, 0) != n || value[n])
        return 400U;
    size_t size = 0U;
    bool exceeds = false;
    for (int i = 0; i < n; ++i) {
        if (value[i] < '0' || value[i] > '9') return 400U;
        const unsigned digit = (unsigned)(value[i] - '0');
        if (exceeds || size > (VR_DESKTOP_GRANT_BODY_MAX - digit) / 10U) exceeds = true;
        else size = size * 10U + digit;
    }
    if (exceeds) return 413U;
    *expected = size;
    return 200U;
}

static int desktop_grant_finish(struct lws *wsi, vr_http_session *session,
                                const vr_http_context *context) {
    if (session->desktop_grant_body_complete) return 0;
    if (session->request_body_length != session->desktop_grant_expected) return -1;
    session->desktop_grant_body_complete = true;
    session->wait_for_body = false;
    vr_desktop_http_cookies cookies = {0};
    vr_desktop_grants_reply reply = {0};
    unsigned status = 401U;
    if (desktop_http_cookie_fields(wsi, &cookies))
        status = vr_desktop_grants_v1_issue(context->database,
            context->config->legacy_internal_secret, cookies.fields, cookies.count,
            (vr_desktop_span){session->request_body, session->request_body_length}, &reply);
    vr_crypto_clear(&cookies, sizeof(cookies));
    int queued;
    if (status == 200U) {
        /* These fields are fixed literals, UUID, base64url and a timestamp. */
        char payload[256];
        const int n = snprintf(payload, sizeof(payload),
            "{\"token\":\"%s\",\"desktop_type\":\"%s\",\"resource_id\":\"%s\","
            "\"expires_at\":\"%s\",\"reconnect_limit\":%u}",
            reply.token, reply.desktop_type, reply.resource_id, reply.expires_at, reply.reconnect_limit);
        queued = n > 0 && (size_t)n < sizeof(payload)
            ? queue_response(wsi, session, 200U, payload)
            : queue_render_management_detail(wsi, session, 500U, "internal server error");
        vr_crypto_clear(payload, sizeof(payload));
    } else {
        queued = queue_render_management_detail(wsi, session, status,
            reply.detail ? reply.detail : "not authorized");
    }
    vr_desktop_grants_reply_clear(&reply);
    return queued;
}

static int desktop_grant_begin(struct lws *wsi, vr_http_session *session,
                               const vr_http_context *context) {
    session->desktop_grant_request = true;
    if (strcmp(session->method, "POST"))
        return queue_response_with_type_allow(wsi, session, 405U, "", NULL, NULL, NULL, "POST");
    if (!desktop_cookie_authorized(wsi, context))
        return queue_render_management_detail(wsi, session, 401U, "not authorized");
    const unsigned status = desktop_grant_length(wsi, &session->desktop_grant_expected);
    if (status != 200U)
        return queue_render_management_detail(wsi, session, status, status == 413U
            ? "payload too large: desktop grant payload too large"
            : "invalid input: unambiguous desktop grant content length required");
    if (session->desktop_grant_expected == 0U) return desktop_grant_finish(wsi, session, context);
    session->wait_for_body = true;
    lws_set_timeout(wsi, PENDING_TIMEOUT_HTTP_CONTENT, 30);
    return 0;
}

static int desktop_grant_feed(struct lws *wsi, vr_http_session *session,
                              const void *input, size_t length) {
    if (session->response_pending && session->dictionary_early_response) return 0;
    if (!session->wait_for_body || session->response_pending ||
        session->request_body_length > session->desktop_grant_expected ||
        length > session->desktop_grant_expected - session->request_body_length) return -1;
    return append_request_body(wsi, session, input, length);
}

#if defined(LWS_WITH_UNIX_SOCK) && defined(LWS_WITH_CUSTOM_HEADERS)
static const char *const desktop_proxy_headers[] = {
    "x-original-uri:", "x-desktop-grant:", "x-desktop-resource:"
};

typedef struct {
    unsigned count[3];
    char values[3][VR_DESKTOP_GRANT_URI_MAX + 1U];
} vr_desktop_http_proxy;

static bool desktop_proxy_peer(struct lws *wsi, const vr_config *config) {
    const int fd = lws_get_socket_fd(wsi);
    struct sockaddr_un local = {0};
    socklen_t address_length = sizeof(local);
    struct ucred peer = {0};
    socklen_t peer_length = sizeof(peer);
    return config->desktop_auth_socket && fd >= 0 &&
        getsockname(fd, (struct sockaddr *)&local, &address_length) == 0 &&
        local.sun_family == AF_UNIX &&
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_length) == 0 &&
        peer_length == sizeof(peer) && peer.pid > 0 &&
        (uint32_t)peer.uid == config->desktop_proxy_uid;
}

static void desktop_proxy_header_count(const char *name, int length, void *opaque) {
    vr_desktop_http_proxy *proxy = opaque;
    if (length < 0) return;
    for (size_t i = 0U; i < sizeof(proxy->count) / sizeof(proxy->count[0]); ++i)
        if ((size_t)length == strlen(desktop_proxy_headers[i]) &&
            strncasecmp(name, desktop_proxy_headers[i], (size_t)length) == 0 &&
            proxy->count[i] < 2U) ++proxy->count[i];
}

static bool desktop_proxy_header(struct lws *wsi, vr_desktop_http_proxy *proxy,
                                 size_t i, vr_desktop_span *out) {
    const char *name = desktop_proxy_headers[i];
    const int name_length = (int)strlen(name);
    const int n = lws_hdr_custom_length(wsi, name, name_length);
    if (n < 0) return proxy->count[i] == 0U;
    if (proxy->count[i] != 1U || (size_t)n >= sizeof(proxy->values[i]) ||
        lws_hdr_custom_copy(wsi, proxy->values[i], (int)sizeof(proxy->values[i]),
                            name, name_length) != n ||
        !desktop_http_header_value(proxy->values[i], (size_t)n)) return false;
    *out = (vr_desktop_span){proxy->values[i], (size_t)n};
    return true;
}

static int desktop_authorized_empty(struct lws *wsi) {
    unsigned char headers[LWS_PRE + 256U];
    unsigned char *start = headers + LWS_PRE, *p = start, *end = headers + sizeof(headers);
    if (lws_add_http_header_status(wsi, 204U, &p, end) ||
        lws_add_http_header_by_name(wsi, (const unsigned char *)"cache-control:",
                                    (const unsigned char *)"private, no-store", 17, &p, end) ||
        lws_finalize_write_http_header(wsi, start, &p, end)) return -1;
    return lws_http_transaction_completed(wsi) ? -1 : 0;
}

static int desktop_authorizer_dispatch(struct lws *wsi, vr_http_session *session,
                                       const vr_http_context *context) {
    session->desktop_grant_request = true;
    if ((strcmp(session->path, "/desktop/authorize") &&
         strcmp(session->path, "/api/v1/desktop/authorize")) ||
        !desktop_proxy_peer(wsi, context->config))
        return queue_response(wsi, session, 404U, "{\"detail\":\"not found\"}");
    if (strcmp(session->method, "GET") && strcmp(session->method, "HEAD"))
        return queue_response_with_type_allow(wsi, session, 405U, "", NULL, NULL, NULL, "GET,HEAD");
    size_t body_length = 0U;
    if (desktop_grant_length(wsi, &body_length) != 200U || body_length != 0U ||
        lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_URI_ARGS) > 0)
        return queue_render_management_detail(wsi, session, 400U,
            "invalid input: desktop authorization requires a bodyless request");
    session->desktop_grant_body_complete = true;

    vr_desktop_http_cookies cookies = {0};
    vr_desktop_http_proxy proxy = {0};
    vr_desktop_grants_proxy_headers scope = {0};
    vr_desktop_grants_reply reply = {0};
    unsigned status = 401U;
    if (desktop_http_cookie_fields(wsi, &cookies)) {
        /* Invalid scope remains empty so that the service checks the Cookie
         * before returning a scope denial, in the same order as Rust. */
        if (lws_hdr_custom_name_foreach(wsi, desktop_proxy_header_count, &proxy) == 0 &&
            desktop_proxy_header(wsi, &proxy, 0U, &scope.original_uri) &&
            desktop_proxy_header(wsi, &proxy, 1U, &scope.grant) &&
            desktop_proxy_header(wsi, &proxy, 2U, &scope.resource)) {
            scope.original_uri_count = proxy.count[0];
            scope.grant_count = proxy.count[1];
            scope.resource_count = proxy.count[2];
        } else {
            scope = (vr_desktop_grants_proxy_headers){0};
        }
        status = vr_desktop_grants_v1_authorize(context->database,
            context->config->legacy_internal_secret, cookies.fields, cookies.count, &scope, &reply);
    }
    vr_crypto_clear(&cookies, sizeof(cookies));
    vr_crypto_clear(&proxy, sizeof(proxy));
    const char *detail = reply.detail ? reply.detail : "not authorized";
    vr_desktop_grants_reply_clear(&reply);
    return status == 204U ? desktop_authorized_empty(wsi)
        : queue_render_management_detail(wsi, session, status, detail);
}
#endif
