/* The first HTTP hop attests the raw request line. LWS's parsed target is
 * used only to confirm which route and account the attestation describes. */
#if defined(__linux__) && defined(SO_PEERCRED) && defined(LWS_WITH_UNIX_SOCK) && \
    defined(LWS_WITH_CUSTOM_HEADERS) && defined(LWS_WITH_HTTP_UNCOMMON_HEADERS)
#define VR_HAVE_SAU_DELETE_INGRESS 1
#endif

static bool sau_account_delete_config_valid(const vr_config *config, const char *role,
                                            vr_error *error) {
    if (!config->sau_account_delete_proxy_uid) return true;
#ifdef VR_HAVE_SAU_DELETE_INGRESS
    if ((!strcmp(role, "orchestrator_api") || !strcmp(role, "social_publisher")) &&
        config->http_socket_path && config->bind_port == 0U && !config->bind_host[0] &&
        config->sau_account_delete_proxy_uid != UINT32_MAX &&
        config->sau_account_delete_proxy_uid != (uint32_t)geteuid()) return true;
    vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
        "SAU account deletion requires the API or SAU role, an exclusive filesystem socket and a distinct nonroot proxy UID");
#else
    (void)role;
    vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
        "SAU account deletion requires Linux peer credentials and libwebsockets Unix sockets, custom headers and DELETE support");
#endif
    return false;
}

#ifdef VR_HAVE_SAU_DELETE_INGRESS
static const char *const sau_delete_headers[] = {
    "x-videoroll-original-method:", "x-videoroll-original-target:"
};

static void sau_delete_count_headers(const char *name, int length, void *opaque) {
    unsigned *counts = opaque;
    for (size_t i = 0; i < sizeof(sau_delete_headers) / sizeof(sau_delete_headers[0]); ++i)
        if (length > 0 && (size_t)length == strlen(sau_delete_headers[i]) &&
            !strncasecmp(name, sau_delete_headers[i], (size_t)length) && counts[i] < 2U)
            ++counts[i];
}

static bool sau_delete_proof_matches(struct lws *wsi, size_t i, const char *value) {
    char bytes[VR_HTTP_PATH_CAPACITY];
    const char *name = sau_delete_headers[i];
    const int name_length = (int)strlen(name);
    const size_t n = strlen(value);
    return n < sizeof(bytes) && lws_hdr_custom_length(wsi, name, name_length) == (int)n &&
        lws_hdr_custom_copy(wsi, bytes, (int)sizeof(bytes), name, name_length) == (int)n &&
        !memcmp(bytes, value, n + 1U);
}

static bool sau_delete_peer_matches(struct lws *wsi, uint32_t uid) {
    const int fd = lws_get_socket_fd(wsi);
    struct sockaddr_un local = {0};
    socklen_t local_size = sizeof(local);
    struct ucred peer = {0};
    socklen_t peer_size = sizeof(peer);
    return fd >= 0 && getsockname(fd, (struct sockaddr *)&local, &local_size) == 0 &&
        local.sun_family == AF_UNIX &&
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) == 0 &&
        peer_size == sizeof(peer) && peer.pid > 0 && (uint32_t)peer.uid == uid;
}

static bool sau_delete_absent_header(struct lws *wsi, enum lws_token_indexes token) {
    char empty[1];
    return lws_hdr_total_length(wsi, token) == 0 &&
        lws_hdr_copy_fragment(wsi, empty, (int)sizeof(empty), token, 0) < 0;
}

static bool sau_delete_bodyless(struct lws *wsi) {
    const enum lws_token_indexes cl = WSI_TOKEN_HTTP_CONTENT_LENGTH;
    char zero[2], empty[1];
    if (!sau_delete_absent_header(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING) ||
        !sau_delete_absent_header(wsi, WSI_TOKEN_HTTP_EXPECT) ||
        !sau_delete_absent_header(wsi, WSI_TOKEN_UPGRADE)) return false;
#if defined(LWS_ROLE_H2) || defined(LWS_HTTP_HEADERS_ALL)
    if (!sau_delete_absent_header(wsi, WSI_TOKEN_HTTP_COLON_METHOD)) return false;
#endif
    if (sau_delete_absent_header(wsi, cl)) return true;
    return lws_hdr_total_length(wsi, cl) == 1 &&
        lws_hdr_copy_fragment(wsi, zero, (int)sizeof(zero), cl, 0) == 1 &&
        zero[0] == '0' && zero[1] == '\0' &&
        lws_hdr_fragment_length(wsi, cl, 1) <= 0 &&
        lws_hdr_copy_fragment(wsi, empty, (int)sizeof(empty), cl, 1) < 0;
}

static bool sau_delete_canonical_target(const char *path, bool native) {
    const char *prefix = native ? "/accounts/" : "/api/v1/settings/publish/social/accounts/";
    const size_t prefix_length = strlen(prefix);
    if (strlen(path) != prefix_length + 36U || memcmp(path, prefix, prefix_length))
        return false;
    const char *id = path + prefix_length;
    for (size_t i = 0; i < 36U; ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (id[i] != '-') return false;
        } else if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}
#endif

static bool sau_account_delete_ingress_qualified(struct lws *wsi, const vr_http_session *session,
                                                 const vr_config *config, bool native) {
#ifdef VR_HAVE_SAU_DELETE_INGRESS
    unsigned counts[sizeof(sau_delete_headers) / sizeof(sau_delete_headers[0])] = {0};
    return config->sau_account_delete_proxy_uid && config->http_socket_path &&
        !strcmp(session->method, "DELETE") && sau_delete_canonical_target(session->path, native) &&
        sau_delete_peer_matches(wsi, config->sau_account_delete_proxy_uid) &&
        sau_delete_absent_header(wsi, WSI_TOKEN_HTTP_URI_ARGS) && sau_delete_bodyless(wsi) &&
        lws_hdr_custom_name_foreach(wsi, sau_delete_count_headers, counts) == 0 &&
        counts[0] == 1U && counts[1] == 1U && sau_delete_proof_matches(wsi, 0U, "DELETE") &&
        sau_delete_proof_matches(wsi, 1U, session->path);
#else
    (void)wsi;
    (void)session;
    (void)config;
    (void)native;
    return false;
#endif
}
