#define _POSIX_C_SOURCE 200809L
#include "agent_provider_cache.h"
#include "videoroll/egress_fetch_http.h"
#include "videoroll/egress_resolver_stage.h"
#include <expat.h>
#include <netdb.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

/* Revalidate all DNS answers even on a cache hit. The real egress gateway re-resolves,
 * pins the peer and checks TLS separately at dispatch. No redirection is allowed. */
static vr_egress_resolver_pool *dns;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static bool resolve(const char *host, uint16_t port, struct sockaddr_storage *out, size_t cap,
                    size_t *n, void *ctx) {
    (void)ctx;
    struct addrinfo hints = {.ai_family = AF_UNSPEC,
                             .ai_socktype = SOCK_STREAM,
                             .ai_flags = AI_NUMERICSERV},
                    *answers = NULL;
    char service[8];
    snprintf(service, sizeof(service), "%u", port);
    if (getaddrinfo(host, service, &hints, &answers))
        return false;
    bool ok = true;
    for (struct addrinfo *a = answers; a; a = a->ai_next) {
        if (!a->ai_addr || a->ai_addrlen > sizeof(*out) || *n >= cap) {
            ok = false;
            break;
        }
        memcpy(&out[(*n)++], a->ai_addr, a->ai_addrlen);
    }
    freeaddrinfo(answers);
    return ok && *n;
}
static void init(void) { dns = vr_egress_resolver_pool_create(8, resolve, NULL); }
static bool allowed(const char *url, uint64_t deadline) {
    vr_egress_target target;
    vr_egress_rejection e;
    if (strpbrk(url, "?#") || !vr_egress_target_candidate(url, strlen(url), &target, &e) ||
        !target.https)
        return false;
    pthread_once(&once, init);
    if (!dns)
        return false;
    vr_egress_resolver_job *j = NULL;
    uint64_t limit = at_now() + 3000;
    vr_egress_resolve_state state =
        vr_egress_resolver_submit(dns, &target, (int64_t)(deadline < limit ? deadline : limit), &j);
    struct sockaddr_storage addr;
    while (state == VR_EGRESS_RESOLVE_PENDING) {
        nanosleep(&(struct timespec){0, 10000000}, NULL);
        state = vr_egress_resolver_poll(j, &addr, &e);
    }
    if (j)
        vr_egress_resolver_job_release(j);
    return state == VR_EGRESS_RESOLVE_OK;
}
/* Conservative structured article extraction. No external entities, scripts or links. */
typedef struct {
    XML_Parser parser;
    unsigned depth, skip, article, nodes;
    size_t used;
    char text[500001];
} article;
static void open_tag(void *arg, const char *name, const char **attrs) {
    (void)attrs;
    article *a = arg;
    if (++a->nodes > 8000 || ++a->depth > 128) {
        XML_StopParser(a->parser, XML_FALSE);
        return;
    }
    if (a->skip)
        return;
    if (!strcasecmp(name, "script") || !strcasecmp(name, "style") || !strcasecmp(name, "nav") ||
        !strcasecmp(name, "footer") || !strcasecmp(name, "header") || !strcasecmp(name, "aside") ||
        !strcasecmp(name, "template"))
        a->skip = a->depth;
    if (!a->article && (!strcasecmp(name, "article") || !strcasecmp(name, "main")))
        a->article = a->depth;
}
static void close_tag(void *arg, const char *name) {
    (void)name;
    article *a = arg;
    if (a->depth == a->skip)
        a->skip = 0;
    if (a->depth == a->article)
        a->article = 0;
    a->depth--;
    if (a->used && a->used < 500000)
        a->text[a->used++] = ' ';
}
static void chars(void *arg, const char *text, int n) {
    article *a = arg;
    if (a->skip || !a->article)
        return;
    if ((size_t)n > 500000 - a->used) {
        XML_StopParser(a->parser, XML_FALSE);
        return;
    }
    memcpy(a->text + a->used, text, (size_t)n);
    a->used += (size_t)n;
}
static void deny_dtd(void *arg, const char *n, const char *id, const char *pub, int subset) {
    (void)n;
    article *a = arg;
    if (id || pub || subset)
        XML_StopParser(a->parser, XML_FALSE);
}
static atomic_uint parsers;
char *at_page_text(const char *src, size_t n, bool html) {
    if (!src || !n || n > 500000)
        return NULL;
    size_t tags = 0;
    for (int32_t i = 0; i < (int32_t)n;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)src, i, (int32_t)n, cp);
        if (cp < 0 || (u_charType(cp) == U_CONTROL_CHAR && cp != 9 && cp != 10 && cp != 13) ||
            (html && cp == '<' && ++tags > 12000))
            return NULL;
    }
    article *a = NULL;
    if (html) {
        if (atomic_fetch_add(&parsers, 1) >= 2) {
            atomic_fetch_sub(&parsers, 1);
            return NULL;
        }
        a = calloc(1, sizeof(*a));
        if (a)
            a->parser = XML_ParserCreate("UTF-8");
        bool ok = a && a->parser;
        if (ok) {
            XML_SetUserData(a->parser, a);
            XML_SetElementHandler(a->parser, open_tag, close_tag);
            XML_SetCharacterDataHandler(a->parser, chars);
            XML_SetStartDoctypeDeclHandler(a->parser, deny_dtd);
            ok = XML_Parse(a->parser, src, (int)n, 1) == XML_STATUS_OK;
            XML_ParserFree(a->parser);
        }
        atomic_fetch_sub(&parsers, 1);
        if (!ok) {
            free(a);
            return NULL;
        }
        src = a->text;
        n = a->used;
    }
    char *text = malloc(20001);
    if (!text) {
        free(a);
        return NULL;
    }
    size_t used = 0, count = 0;
    bool gap = false;
    for (int32_t i = 0; i < (int32_t)n && count < 5000;) {
        int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t *)src, i, (int32_t)n, cp);
        /* Numeric character references can introduce C1 controls after XML decoding. */
        if (cp < 0 || (u_charType(cp) == U_CONTROL_CHAR && cp != 9 && cp != 10 && cp != 13)) {
            free(a);
            free(text);
            return NULL;
        }
        if (u_isUWhiteSpace(cp)) {
            gap = used != 0;
            continue;
        }
        if (gap) {
            text[used++] = ' ';
            gap = false;
            if (++count == 5000)
                break;
        }
        memcpy(text + used, src + start, (size_t)(i - start));
        used += (size_t)(i - start);
        count++;
    }
    free(a);
    text[used] = 0;
    if (!count || (html && count < 140)) {
        free(text);
        return NULL;
    }
    return text;
}
static yyjson_doc *fetch_page(at_session *s, void *ctx, double *cooldown) {
    (void)cooldown;
    const char *url = ctx;
    if (!at_reserve_http(s, "page", 2))
        return NULL;
    uint64_t now = at_now();
    if (now + 1000 >= s->deadline)
        return NULL;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *v = yyjson_mut_obj(d), *headers = yyjson_mut_obj(d);
    bool ok = v && headers && yyjson_mut_obj_add_str(d, v, "url", url) &&
              yyjson_mut_obj_add_uint(d, v, "timeout",
                                      s->deadline - now > 12000 ? 12 : (s->deadline - now) / 1000) &&
              yyjson_mut_obj_add_uint(d, v, "max_bytes", 500000) &&
              yyjson_mut_obj_add_uint(d, v, "redirects", 0) &&
              yyjson_mut_obj_add_str(d, headers, "accept", "text/html, text/plain;q=0.9") &&
              yyjson_mut_obj_add_val(d, v, "headers", headers);
    char *raw = ok ? yyjson_mut_val_write(v, 0, NULL) : NULL, *response = NULL;
    yyjson_mut_doc_free(d);
    if (!raw)
        return NULL;
    vr_egress_fetch_error error = {0};
    ok = vr_egress_fetch_http(raw, strlen(raw), NULL, &response, &error);
    free(raw);
    if (!ok)
        return error.status == 403 ? at_read("[]") : NULL;
    yyjson_doc *payload = at_read(response);
    free(response);
    yyjson_val *root = yyjson_doc_get_root(payload);
    unsigned status = (unsigned)yyjson_get_uint(yyjson_obj_get(root, "status_code"));
    char *text = NULL;
    if (!status || status >= 500 || status == 429) {
        yyjson_doc_free(payload);
        return NULL;
    }
    const char *mime = at_text(yyjson_obj_get(root, "headers"), "content-type"),
               *base64 = at_text(root, "body_base64");
    size_t m = strcspn(mime, ";"), n = strlen(base64);
    bool plain = m == 10 && !strncasecmp(mime, "text/plain", 10),
         html = (m == 9 && !strncasecmp(mime, "text/html", 9)) ||
                (m == 21 && !strncasecmp(mime, "application/xhtml+xml", 21));
    if (status >= 200 && status < 300 && !yyjson_is_true(yyjson_obj_get(root, "truncated")) &&
        (plain || html) && n && n <= 666668 && n % 4 == 0) {
        unsigned char *body = malloc(n);
        if (body) {
            int len = EVP_DecodeBlock(body, (const unsigned char *)base64, (int)n);
            if (len >= 3) {
                len -= (base64[n - 1] == '=') + (base64[n - 2] == '=');
                text = at_page_text((char *)body, (size_t)len, html);
            }
            free(body);
        }
    }
    yyjson_doc_free(payload);
    if (!text)
        return at_read("[]");
    d = yyjson_mut_doc_new(NULL);
    v = yyjson_mut_obj(d);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    ok = v && a && yyjson_mut_obj_add_str(d, v, "title", "") &&
         yyjson_mut_obj_add_str(d, v, "url", url) && yyjson_mut_obj_add_strcpy(d, v, "snippet", text) &&
         yyjson_mut_arr_append(a, v);
    free(text);
    return at_finish(d, ok ? a : NULL);
}
yyjson_doc *at_page(const vr_agent_tools *t, const vr_agent_job *job, yyjson_val *first,
                    uint64_t deadline, vr_error *e) {
    const char *url = at_text(first, "url");
    if (!t->enabled || !t->web_enabled || !t->page_enabled || !t->max_web)
        return NULL;
    if (!allowed(url, deadline))
        return at_read("null");
    char provider[65], key[65];
    uint64_t now = at_now();
    at_session s;
    if (now >= deadline ||
        !vr_agent_provider_identity("public_page", "egress-policy-v1", NULL, provider) ||
        !vr_agent_provider_identity(provider, url, NULL, key) ||
        !at_open(&s, t, job, deadline - now, e))
        return NULL;
    yyjson_doc *rows = at_cached(&s, provider, key, 300, 4, fetch_page, (void *)url);
    bool live = at_live(&s);
    PQfinish(s.db);
    if (!live || !rows) {
        yyjson_doc_free(rows);
        return NULL;
    }
    yyjson_val *row = yyjson_arr_get(yyjson_doc_get_root(rows), 0);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *v = row ? yyjson_val_mut_copy(d, row) : yyjson_mut_null(d);
    if (row && (strcmp(url, at_text(row, "url")) ||
                !yyjson_mut_obj_put(v, yyjson_mut_str(d, "title"),
                                    yyjson_mut_strcpy(d, at_text(first, "title")))))
        v = NULL;
    yyjson_doc_free(rows);
    return at_finish(d, v);
}
