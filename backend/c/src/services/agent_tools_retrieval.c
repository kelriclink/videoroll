#define _POSIX_C_SOURCE 200809L
#include "agent_provider_cache.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/rag_lexical_candidates.h"
#include "videoroll/subtitle_knowledge_term.h"
#include "videoroll/wiki_response_fixture.h"
#include <curl/curl.h>
#include <math.h>
#include <strings.h>

#define WIKI "https://en.wikipedia.org/w/api.php"
static yyjson_doc *original_hits(PGconn *db, const vr_agent_tools *t, yyjson_val *terms,
                                 const char *query) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    vr_rag_lexical_candidates rows = {0};
    yyjson_doc *out = NULL;
    char *keys = NULL;
    if (!a || !t->target_lang)
        goto done;
    if (query) {
        if (!vr_rag_candidates_generate(query, strlen(query), &rows))
            goto done;
        for (size_t i = 0; i < rows.count; i++)
            if (!yyjson_mut_arr_add_strncpy(d, a, rows.values[i], rows.lengths[i]))
                goto done;
    } else {
        size_t i, n;
        yyjson_val *row;
        yyjson_arr_foreach(terms, i, n, row) {
            char *v = vr_knowledge_term_normalize(at_text(row, "source"));
            bool ok = v && yyjson_mut_arr_add_strcpy(d, a, v);
            free(v);
            if (!ok)
                goto done;
        }
    }
    keys = yyjson_mut_val_write(a, 0, NULL);
    if (!keys)
        goto done;
    const char *select =
        query ? "SELECT * FROM translation_knowledge_items WHERE ($3='' OR domain='' OR domain=$3) "
              : "SELECT DISTINCT ON (normalized_term) * FROM translation_knowledge_items WHERE "
                "(domain='' OR domain=$3) ";
    const char *order = query ? "ORDER BY confidence DESC,updated_at DESC,id LIMIT $4"
                              : "ORDER BY normalized_term,(domain=$3) DESC,(status='approved') "
                                "DESC,confidence DESC,updated_at DESC,id LIMIT $4";
    char sql[1400], cap[16];
    snprintf(cap, sizeof(cap), "%u", query ? (t->top_k > 12 ? 50 : (t->top_k ? t->top_k : 8) * 4) : 25);
    snprintf(sql, sizeof(sql),
             "WITH hits AS (%s AND native_scope IS NULL AND item_type='term' AND target_lang=$1 AND "
             "status IN ('approved','auto_approved') AND normalized_term IN (SELECT "
             "jsonb_array_elements_text($2::jsonb)) %s) SELECT "
             "coalesce(jsonb_agg(jsonb_build_object('id',id,'kind','term','title',term,'source_ref','"
             "translation_knowledge_items','content','术语：'||term||chr(10)||'译法：'||translation||"
             "chr(10)||'领域：'||domain||chr(10)||'说明：'||description,'score',1.0,'scope','global'%s)"
             "),'[]') FROM hits",
             select, order, query ? "" : ",'normalized_term',normalized_term");
    PGresult *r = PQexecParams(db, sql, 4, NULL,
                               (const char *[]){t->target_lang, keys, t->domain ? t->domain : "", cap},
                               NULL, NULL, 0);
    if (PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r))
        out = at_read(PQgetvalue(r, 0, 0));
    PQclear(r);
done:
    free(keys);
    vr_rag_candidates_clear(&rows);
    yyjson_mut_doc_free(d);
    return out;
}
yyjson_doc *vr_agent_reviewed(void *ctx, yyjson_val *terms, vr_error *e) {
    vr_agent_tools *t = ctx;
    vr_error_clear(e);
    if (!t || !t->enabled || !yyjson_is_arr(terms))
        return NULL;
    if (!t->original_enabled || !yyjson_arr_size(terms))
        return at_read("[]");
    if (!t->conninfo || !*t->conninfo)
        return NULL;
    PGconn *db = PQconnectdbParams((const char *[]){"dbname", "connect_timeout", NULL},
                                   (const char *[]){t->conninfo, "5", NULL}, 1);
    PGresult *setup = PQexec(db, "SET statement_timeout='3s'");
    yyjson_doc *out =
        PQresultStatus(setup) == PGRES_COMMAND_OK ? original_hits(db, t, terms, NULL) : NULL;
    PQclear(setup);
    PQfinish(db);
    if (!out)
        vr_error_set(e, VR_ERROR_UNAVAILABLE, "approved knowledge lookup failed");
    return out;
}
static yyjson_doc *knowledge(at_session *s, const vr_agent_tools *t, const char *q) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    yyjson_doc *rows[2] = {0};
    const char *seen[5];
    size_t count = 0;
    bool ok = false;
    for (int k = 0; k < 2; k++) {
        vr_agent_lookup fn = k ? t->native : t->original;
        if (!fn && !(k ? t->native_enabled : t->original_enabled))
            continue;
        uint64_t now = at_now();
        if (now >= s->deadline)
            goto done;
        rows[k] = fn  ? fn(t->context, s->job, "search_knowledge", q, s->deadline - now, s->error)
                  : k ? at_native_hits(s, t->collection, q)
                      : original_hits(s->db, t, NULL, q);
        yyjson_val *list = yyjson_doc_get_root(rows[k]), *v;
        size_t i, n;
        if (!yyjson_is_arr(list))
            goto done;
        yyjson_arr_foreach(list, i, n, v) {
            if (count >= 5)
                break;
            const char *id = at_text(v, "id");
            if (!*id)
                goto done;
            size_t j = 0;
            while (j < count && strcmp(seen[j], id))
                j++;
            if (j < count)
                continue;
            seen[count++] = id;
            yyjson_mut_val *copy = yyjson_val_mut_copy(d, v);
            const char *title = at_text(v, "title"), *content = at_text(v, "content");
            if (!copy ||
                !yyjson_mut_obj_put(copy, yyjson_mut_str(d, "title"),
                                    yyjson_mut_strncpy(d, title, at_cut(title, 200))) ||
                !yyjson_mut_obj_put(copy, yyjson_mut_str(d, "content"),
                                    yyjson_mut_strncpy(d, content, at_cut(content, 650))) ||
                !yyjson_mut_arr_append(a, copy))
                goto done;
        }
    }
    ok = true;
done:
    yyjson_doc_free(rows[0]);
    yyjson_doc_free(rows[1]);
    return at_finish(d, ok ? a : NULL);
}
static char *url_checked(const char *raw, bool endpoint, bool wiki) {
    if (!raw || strlen(raw) > (endpoint ? 8192U : 2048U) || strpbrk(raw, "\r\n\t"))
        return NULL;
    CURLU *u = curl_url();
    char *host = NULL, *scheme = NULL, *url = NULL, *path = NULL;
    if (!u || curl_url_set(u, CURLUPART_URL, raw, CURLU_DISALLOW_USER) ||
        curl_url_get(u, CURLUPART_HOST, &host, 0) || curl_url_get(u, CURLUPART_SCHEME, &scheme, 0))
        goto done;
    bool loop = !strcmp(host, "127.0.0.1") || !strcasecmp(host, "localhost") || !strcmp(host, "[::1]");
    if (strcmp(scheme, "https") && (!endpoint || !loop || strcmp(scheme, "http")))
        goto done;
    if (wiki && strcmp(raw, WIKI)) {
        const char *allow = getenv("VIDEOROLL_V2_ALLOW_TEST_WIKI_LOOPBACK");
        if (!allow || strcmp(allow, "true") || strcmp(scheme, "http") || strcmp(host, "127.0.0.1") ||
            strpbrk(raw, "?#") || curl_url_get(u, CURLUPART_PATH, &path, 0) ||
            strcmp(path, "/w/api.php"))
            goto done;
    }
    if (endpoint && strchr(raw, '#'))
        goto done;
    curl_url_get(u, CURLUPART_URL, &url, CURLU_NO_DEFAULT_PORT);
done:
    curl_free(path);
    curl_free(host);
    curl_free(scheme);
    curl_url_cleanup(u);
    return url;
}
static yyjson_doc *search_docs(yyjson_val *payload, bool wiki) {
    yyjson_mut_doc *d = NULL;
    vr_error e = {0};
    if (wiki) {
        if (!vr_wiki_response_fixture(payload, &d, &e))
            return NULL;
        yyjson_mut_val *v = yyjson_mut_doc_get_root(d);
        return at_finish(d, yyjson_mut_is_arr(v) ? v : NULL);
    }
    d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = yyjson_mut_arr(d);
    size_t i, n;
    yyjson_val *row;
    yyjson_arr_foreach(yyjson_obj_get(payload, "results"), i, n, row) {
        if (i >= 20 || yyjson_mut_arr_size(a) >= 6)
            break;
        char *url = url_checked(at_text(row, "url"), false, false);
        if (!url)
            continue;
        const char *title = at_text(row, "title"), *body = at_string(yyjson_obj_get(row, "content"));
        if (!body)
            body = at_text(row, "snippet");
        yyjson_mut_val *v = yyjson_mut_obj(d);
        bool ok = v && yyjson_mut_obj_add_strcpy(d, v, "url", url) &&
                  yyjson_mut_obj_add_strncpy(d, v, "title", title, at_cut(title, 200)) &&
                  yyjson_mut_obj_add_strncpy(d, v, "snippet", body, at_cut(body, 1000)) &&
                  yyjson_mut_arr_append(a, v);
        curl_free(url);
        if (!ok)
            return at_finish(d, NULL);
    }
    return at_finish(d, a);
}
typedef struct {
    at_session *s;
    size_t cap, len;
    char *body;
    uint64_t tick;
    double delay;
    bool lost;
} stream;
static size_t write_body(char *p, size_t size, size_t count, void *ctx) {
    stream *b = ctx;
    size_t n = size * count;
    if (n > b->cap - b->len)
        return 0;
    memcpy(b->body + b->len, p, n);
    b->len += n;
    return n;
}
static size_t header(char *p, size_t size, size_t count, void *ctx) {
    stream *b = ctx;
    size_t n = size * count;
    if (n > 12 && n < 100 && !strncasecmp(p, "Retry-After:", 12)) {
        char v[100] = {0}, *end;
        memcpy(v, p + 12, n - 12);
        double x = strtod(v, &end);
        if (end != v && isfinite(x) && !end[strspn(end, " \t\r\n")])
            b->delay = fmax(1, fmin(60, x));
    }
    return n;
}
static int progress(void *ctx, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    stream *st = ctx;
    uint64_t now = at_now();
    if (now >= st->s->deadline)
        return 1;
    if (now - st->tick >= 3000) {
        st->tick = now;
        st->lost = !at_live(st->s);
    }
    return st->lost;
}
typedef struct {
    const char *url, *token;
    unsigned max;
    bool wiki;
} request;
static yyjson_doc *fetch(at_session *s, void *context, double *cooldown) {
    request *q = context;
    stream st = {.s = s, .cap = q->wiki ? 512 * 1024 : 4 * 1024 * 1024};
    if (q->wiki && !at_pause(s, 200))
        return NULL;
    CURL *h = curl_easy_init();
    struct curl_slist *headers = curl_slist_append(NULL, "Accept: application/json");
    yyjson_doc *out = NULL;
    st.body = malloc(st.cap);
    if (!h || !headers || !st.body)
        goto done;
#define OPT(k, v)                                                                                      \
    do {                                                                                               \
        if (curl_easy_setopt(h, k, v) != CURLE_OK)                                                     \
            goto done;                                                                                 \
    } while (0)
    OPT(CURLOPT_URL, q->url);
    OPT(CURLOPT_HTTPHEADER, headers);
    OPT(CURLOPT_FOLLOWLOCATION, 0L);
    OPT(CURLOPT_MAXREDIRS, 0L);
    OPT(CURLOPT_PROTOCOLS_STR, "https,http");
    OPT(CURLOPT_PROXY, "");
    OPT(CURLOPT_NOSIGNAL, 1L);
    OPT(CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)st.cap);
    OPT(CURLOPT_WRITEFUNCTION, write_body);
    OPT(CURLOPT_WRITEDATA, &st);
    OPT(CURLOPT_HEADERFUNCTION, header);
    OPT(CURLOPT_HEADERDATA, &st);
    OPT(CURLOPT_XFERINFOFUNCTION, progress);
    OPT(CURLOPT_XFERINFODATA, &st);
    OPT(CURLOPT_NOPROGRESS, 0L);
    if (q->wiki) {
        OPT(CURLOPT_USERAGENT, "VideoRoll-Rust/0.1 (https://github.com/kelriclink/videoroll)");
    } else if (q->token) {
        if (strpbrk(q->token, "\r\n"))
            goto done;
        OPT(CURLOPT_HTTPAUTH, CURLAUTH_BEARER);
        OPT(CURLOPT_XOAUTH2_BEARER, q->token);
    }
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (!at_reserve_http(s, q->wiki ? "wiki" : "web", q->max))
            break;
        st.tick = at_now();
        if (st.tick >= s->deadline)
            break;
        uint64_t ms = s->deadline - st.tick;
        OPT(CURLOPT_TIMEOUT_MS, (long)(ms > 12000 ? 12000 : ms));
        st.len = 0;
        st.delay = 2;
        CURLcode rc = curl_easy_perform(h);
        long status = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        if (st.lost)
            break;
        if (status == 429) {
            *cooldown = st.delay;
            break;
        }
        if (rc == CURLE_OK && status >= 200 && status < 300) {
            yyjson_doc *payload = at_serde(st.body, st.len);
            if (payload)
                out = search_docs(yyjson_doc_get_root(payload), q->wiki);
            yyjson_doc_free(payload);
            break;
        }
        bool transient = rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT ||
                         rc == CURLE_RECV_ERROR || rc == CURLE_PARTIAL_FILE || status == 408 ||
                         status == 500 || status == 502 || status == 503 || status == 504;
        if (!transient || attempt == 2 || !at_pause(s, 500U << attempt))
            break;
    }
done:
    curl_easy_cleanup(h);
    curl_slist_free_all(headers);
    free(st.body);
    return out;
#undef OPT
}
/* application/x-www-form-urlencoded (url::Url::query_pairs_mut), including space and tilde. */
static void encode(const char *q, char *out) {
    static const char h[] = "0123456789ABCDEF";
    for (; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            strchr("*-._", c))
            *out++ = (char)c;
        else if (c == ' ')
            *out++ = '+';
        else {
            *out++ = '%';
            *out++ = h[c >> 4];
            *out++ = h[c & 15];
        }
    }
    *out = 0;
}
static yyjson_doc *search(at_session *s, vr_agent_tools *t, const char *q, bool wiki) {
    const char *raw = wiki ? getenv("VIDEOROLL_V2_TEST_WIKI_ENDPOINT") : t->endpoint;
    if (wiki && !raw)
        raw = WIKI;
    if (!vr_curl_runtime_init(s->error))
        return NULL;
    char *base = url_checked(raw, true, wiki);
    if (!base)
        return NULL;
    char escaped[3001], url[12288], provider[65], key[65];
    encode(q, escaped);
    int n =
        wiki
            ? snprintf(
                  url, sizeof(url),
                  "%s?action=query&generator=search&gsrsearch=%s&gsrnamespace=0&gsrlimit=3&prop="
                  "extracts&exintro=1&explaintext=1&exchars=1200&exlimit=3&format=json&formatversion=2",
                  base, escaped)
            : snprintf(url, sizeof(url), "%s%cq=%s&format=json", base, strchr(base, '?') ? '&' : '?',
                       escaped);
    request r = {url, wiki ? NULL : t->api_key, wiki ? 2 : t->max_web, wiki};
    bool ok =
        n > 0 && (size_t)n < sizeof(url) &&
        vr_agent_provider_identity(wiki ? "wiki" : "search", wiki ? base : raw, r.token, provider) &&
        vr_agent_provider_identity(provider, url, NULL, key);
    curl_free(base);
    return ok ? at_cached(s, provider, key, wiki ? 900 : 60, wiki ? 1 : 4, fetch, &r) : NULL;
}
yyjson_doc *vr_agent_retrieve(void *ctx, const vr_agent_job *job, const char *action, const char *query,
                              uint64_t ms, vr_error *e) {
    vr_agent_tools *t = ctx;
    vr_error_clear(e);
    char *key = vr_agent_query_key(action, query);
    bool wiki = action && !strcmp(action, "wiki_search"),
         local = action && !strcmp(action, "search_knowledge");
    if (!key || !t || !t->enabled ||
        (!local &&
         !(wiki ? t->wiki_enabled : (!strcmp(action, "search_web") && t->web_enabled && t->max_web)))) {
        free(key);
        vr_error_set(e, VR_ERROR_INVALID_ARGUMENT, "research query invalid or disabled");
        return NULL;
    }
    free(key);
    at_session s;
    if (!at_open(&s, t, job, ms, e))
        return NULL;
    char *q = vr_knowledge_term_trim(query, strlen(query));
    yyjson_doc *out = q ? (local ? knowledge(&s, t, q) : search(&s, t, q, wiki)) : NULL;
    free(q);
    if (out && !at_live(&s)) {
        yyjson_doc_free(out);
        out = NULL;
    }
    PQfinish(s.db);
    if (!out && (!e || !e->code))
        vr_error_set(e, VR_ERROR_UNAVAILABLE, "research retrieval unavailable");
    return out;
}
