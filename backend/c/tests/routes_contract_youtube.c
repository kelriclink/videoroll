/* Observe the real LWS HTTP callback and both C contract lookups without
 * opening a port, linking server.c or calling a business handler. */
#include "videoroll/contracts.h"
#include <libwebsockets.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static char observed[512];

static int callback(struct lws *wsi, enum lws_callback_reasons reason,
                    void *user, void *input, size_t length) {
    (void)user;
    (void)input;
    (void)length;
    if (reason == LWS_CALLBACK_HTTP) {
        char *uri = NULL;
        int n = 0;
        int method = lws_http_get_uri_and_method(wsi, &uri, &n);
        if (method != LWSHUMETH_GET || !uri || n <= 0 || (size_t)n >= sizeof(observed) ||
            memchr(uri, '\0', (size_t)n)) {
            observed[0] = '!';
        } else {
            memcpy(observed, uri, (size_t)n);
            observed[n] = '\0';
        }
        return -1; /* No response or keepalive needed. */
    }
    return 0;
}

static const char *handler(const char *path, bool browser) {
    static const char prefix[] = "/api/v1";
    const vr_route_contract *route;
    if (browser) {
        if (strncmp(path, "/api/v1/", sizeof(prefix))) return "invalid-prefix";
        route = vr_legacy_route_find("GET", path + sizeof(prefix) - 1);
    } else {
        route = vr_legacy_route_find_in_service("youtube_ingest", "GET", path);
    }
    return route ? route->handler : "none";
}

static int probe(struct lws_context *ctx, const char *target) {
    int pair[2];
    char request[640], raw[sizeof(observed)];
    const size_t n = strcspn(target, "?");
    const bool browser = strncmp(target, "/api/v1/", 8) == 0;
    const int size = snprintf(request, sizeof(request),
                              "GET %s HTTP/1.1\r\nHost: fixture.invalid\r\n\r\n", target);
    if (size <= 0 || (size_t)size >= sizeof(request) || n >= sizeof(raw)) return 1;
    memcpy(raw, target, n);
    raw[n] = '\0';
    observed[0] = '\0';
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 1;
    int error = 1;
    if (!lws_adopt_socket(ctx, pair[0])) goto done;
    if (write(pair[1], request, (size_t)size) != size) goto done;
    while (!observed[0]) {
        if (lws_service(ctx, 0) < 0) goto done;
    }
    if (observed[0] != '/') goto done;
    printf("%s\t%s\t%s\t%s\n", target, handler(raw, browser), observed, handler(observed, browser));
    error = 0;
done:
    close(pair[1]);
    return error;
}

int main(int argc, char **argv) {
    static const struct lws_protocols protocols[] = {
        {.name = "http", .callback = callback}, {0}
    };
    struct lws_context_creation_info info = {0};
    info.port = CONTEXT_PORT_NO_LISTEN_SERVER;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_VALIDATE_UTF8;
    lws_set_log_level(LLL_ERR, NULL);
    struct lws_context *ctx = lws_create_context(&info);
    if (!ctx) return 1;
    int error = 0;
    for (int i = 1; i < argc; ++i) {
        if (probe(ctx, argv[i])) {
            fprintf(stderr, "LWS fixture failed: %s\n", argv[i]);
            error = 1;
            break;
        }
    }
    lws_context_destroy(ctx);
    return error;
}
