#include "videoroll/bilibili_auth.h"
#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/bilibili_type.h"
#include "videoroll/catalog_dns.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/egress_policy.h"
#include "videoroll/management.h"
#include "videoroll/model_provider.h"
#include "videoroll/model_client.h"
#include "videoroll/model_usage.h"
#include "videoroll/secret_compat.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <inttypes.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <yyjson.h>

#define V1_PARTITION_LIMIT (2U * 1024U * 1024U)
#define V1_MODEL_LIMIT (128U * 1024U)

typedef struct {
    const atomic_bool *cancel;
    const atomic_bool *stopping;
    int64_t deadline_ms;
} v1_budget;

static int64_t v1_clock_ms(clockid_t clock_id) {
    struct timespec time;
    if (clock_gettime(clock_id, &time) != 0 || time.tv_sec < 0 ||
        (uint64_t)time.tv_sec > (uint64_t)(INT64_MAX - 999) / 1000U) return -1;
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static int64_t v1_remaining(const v1_budget *budget) {
    int64_t now = v1_clock_ms(CLOCK_MONOTONIC);
    if (now < 0 || now >= budget->deadline_ms || atomic_load(budget->cancel) ||
        atomic_load(budget->stopping)) return 0;
    return budget->deadline_ms - now;
}

static int v1_status(const vr_error *error) {
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

static void v1_clear(bytes *value) {
    vr_secret_compat_free(value->s, value->n);
    *value = (bytes){0};
}

static bool v1_query(vr_db_transaction *tx, const char *sql, int count,
                     const char *const *args, vr_db_result **result,
                     const v1_budget *budget, vr_error *error) {
    vr_db_result_free(*result);
    *result = NULL;
    return v1_remaining(budget) > 0 &&
        vr_db_transaction_query(tx, sql, count, args, result, error);
}

static int v1_model_snapshot(vr_db_pool *db, const input *in, const v1_budget *budget,
                             vr_model_provider *model, bytes *summary, vr_error *error) {
    static const char settings_sql[] =
        "WITH s AS (SELECT"
        " (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') p,"
        " (SELECT value_json FROM app_settings WHERE key='subtitle.translate') t)"
        " SELECT jsonb_build_object('translate_provider',CASE WHEN jsonb_typeof(p->'translate_provider')='string' THEN p->'translate_provider' END,"
        " 'translate_model_provider_id',CASE WHEN jsonb_typeof(p->'translate_model_provider_id')='string' THEN p->'translate_model_provider_id' END,"
        " 'translate_model_id',CASE WHEN jsonb_typeof(p->'translate_model_id')='string' THEN p->'translate_model_id' END)::text,"
        " jsonb_build_object('default_provider',CASE WHEN jsonb_typeof(t->'default_provider')='string' THEN t->'default_provider' END)::text FROM s"
        " WHERE COALESCE(octet_length(p::text),0)<=2097152"
        " AND COALESCE(octet_length(t::text),0)<=2097152";
    static const char catalog_sql[] =
        "WITH c AS (SELECT value_json->'providers' a FROM app_settings"
        " WHERE key='subtitle.model_providers' AND octet_length(value_json::text)<=2097152),"
        " a AS (SELECT CASE WHEN jsonb_typeof(a)='array' THEN a ELSE '[]'::jsonb END j FROM c),"
        " p AS (SELECT e.j FROM a CROSS JOIN LATERAL jsonb_array_elements(a.j) WITH ORDINALITY e(j,i)"
        " WHERE jsonb_array_length(a.j)<=200 AND jsonb_typeof(e.j->'id')='string'"
        " AND e.j->>'id'=$1 ORDER BY e.i LIMIT 1),"
        " m AS (SELECT e.j FROM p CROSS JOIN LATERAL jsonb_array_elements("
        " CASE WHEN jsonb_typeof(p.j->'models')='array' THEN p.j->'models' ELSE '[]'::jsonb END)"
        " WITH ORDINALITY e(j,i) WHERE jsonb_typeof(e.j->'id')='string' AND e.j->>'id'=$2"
        " ORDER BY e.i LIMIT 1)"
        " SELECT COALESCE((SELECT jsonb_array_length(j) FROM a),0),"
        " jsonb_build_object('providers',COALESCE((SELECT jsonb_build_array(jsonb_build_object("
        " 'id',p.j->'id','base_url',CASE WHEN jsonb_typeof(p.j->'base_url')='string' THEN p.j->'base_url' END,"
        " 'api_type',CASE WHEN jsonb_typeof(p.j->'api_type')='string' THEN p.j->'api_type' END,"
        " 'api_key_enc',CASE WHEN jsonb_typeof(p.j->'api_key_enc')='string' THEN p.j->'api_key_enc' END,"
        " 'timeout_seconds',CASE WHEN jsonb_typeof(p.j->'timeout_seconds')='number' THEN p.j->'timeout_seconds' END,"
        " 'models',COALESCE((SELECT jsonb_build_array(jsonb_build_object('id',m.j->'id',"
        " 'context_window',CASE WHEN jsonb_typeof(m.j->'context_window') IN ('string','number') THEN m.j->'context_window' END,"
        " 'max_output_tokens',CASE WHEN jsonb_typeof(m.j->'max_output_tokens') IN ('string','number') THEN m.j->'max_output_tokens' END,"
        " 'fast_mode',CASE WHEN jsonb_typeof(m.j->'fast_mode')='boolean' THEN m.j->'fast_mode' END,"
        " 'openai_reasoning_effort',CASE WHEN jsonb_typeof(m.j->'openai_reasoning_effort')='string' THEN m.j->'openai_reasoning_effort' END))"
        " FROM m),'[]'::jsonb))) FROM p),'[]'::jsonb))::text";
    static const char summary_sql[] =
        "SELECT CASE WHEN octet_length(value_json->>'summary')<=2097152"
        " THEN NULLIF(btrim(value_json->>'summary'),'') END,"
        " COALESCE(octet_length(value_json->>'summary'),0)<=2097152"
        " FROM app_settings WHERE key=$1";
    vr_db_transaction *tx = NULL;
    vr_db_result *row = NULL;
    yyjson_doc *profile = NULL, *selection = NULL, *catalog = NULL;
    char *request = NULL, *provider_id = NULL, *model_id = NULL;
    bytes catalog_copy = {0};
    int status = 500;
    if (!v1_remaining(budget) || !vr_db_transaction_begin(db, &tx, error) ||
        !v1_query(tx, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY", 0, NULL, &row, budget, error) ||
        !v1_query(tx, "SET LOCAL statement_timeout='3s'", 0, NULL, &row, budget, error) ||
        !v1_query(tx, "SET LOCAL lock_timeout='3s'", 0, NULL, &row, budget, error) ||
        !v1_query(tx, settings_sql, 0, NULL, &row, budget, error) ||
        vr_db_result_rows(row) != 1U) goto done;

    size_t pn = 0, tn = 0;
    const char *p = vr_db_result_value(row, 0, 0, &pn);
    const char *t = vr_db_result_value(row, 0, 1, &tn);
    if (!p || !t) goto done;
    status = vr_bili_type_provider_request(p, pn, t, tn, &request, error);
    if (status != 200) goto done;
    status = 500;
    profile = yyjson_read(p, pn, 0);
    selection = yyjson_read(request, strlen(request), 0);
    if (!profile || !selection) goto done;
    yyjson_val *selected = yyjson_doc_get_root(selection);
    const char *rp = yyjson_get_str(yyjson_obj_get(selected, "provider_id"));
    const char *rm = yyjson_get_str(yyjson_obj_get(selected, "model_id"));
    if (!rp || !rm) goto done;
    if (!vr_model_provider_select(yyjson_doc_get_root(profile), rp, rm, &provider_id, &model_id, error)) {
        status = v1_status(error);
        goto done;
    }
    if (!strcmp(provider_id, "index_translate")) {
        status = fail(error, 400, "Index-Translate must use its own API adapter, not an OpenAI provider");
        goto done;
    }
    const char *ids[] = {provider_id, model_id};
    if (!v1_query(tx, catalog_sql, 2, ids, &row, budget, error) || vr_db_result_rows(row) != 1U) goto done;
    const char *count = vr_db_result_value(row, 0, 0, NULL);
    if (!count) goto done;
    if (strtoul(count, NULL, 10) > 200U) {
        status = fail(error, 400, "provider catalog exceeds configured limit");
        goto done;
    }
    size_t cn = 0;
    const char *c = vr_db_result_value(row, 0, 1, &cn);
    if (!c || cn > SETTINGS_CAP) goto done;
    catalog_copy.n = cn + YYJSON_PADDING_SIZE;
    catalog_copy.s = calloc(catalog_copy.n, 1U);
    if (!catalog_copy.s) goto done;
    memcpy(catalog_copy.s, c, cn);
    catalog = yyjson_read_opts(catalog_copy.s, cn, YYJSON_READ_INSITU, NULL, NULL);
    if (!catalog) goto done;

    /* Release the DB transaction before decoding a credential or dialing. */
    if (in->task[0]) {
        char key[64];
        (void)snprintf(key, sizeof(key), "bilibili.tags.%s", in->task);
        const char *key_param = key;
        if (!v1_query(tx, summary_sql, 1, &key_param, &row, budget, error)) goto done;
        if (vr_db_result_rows(row)) {
            const char *bounded = vr_db_result_value(row, 0, 1, NULL);
            if (!bounded || strcmp(bounded, "t")) {
                status = fail(error, 400, "Bilibili task summary exceeds the size limit");
                goto done;
            }
            const char *text = vr_db_result_value(row, 0, 0, &summary->n);
            if (text && !(summary->s = strndup(text, summary->n))) goto done;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    bool committed = vr_db_transaction_commit(tx, error);
    tx = NULL;
    if (!committed || !v1_remaining(budget)) goto done;
    if (!vr_model_provider_resolve(yyjson_doc_get_root(profile), yyjson_doc_get_root(catalog),
                                   rp, rm, model, error)) {
        status = v1_status(error);
        goto done;
    }
    status = 200;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    yyjson_doc_free(catalog);
    yyjson_doc_free(selection);
    yyjson_doc_free(profile);
    v1_clear(&catalog_copy);
    free(provider_id);
    free(model_id);
    free(request);
    if (status == 500) return fail(error, 500, "Bilibili recommendation settings unavailable");
    return status;
}

typedef struct {
    const v1_budget *budget;
    int64_t deadline_ms;
    struct sockaddr_storage pin;
    curl_socket_t fd;
    bytes body;
    size_t limit;
    bool opened, verified, overflow;
} v1_exchange;

static bool v1_exchange_active(const v1_exchange *exchange) {
    int64_t now = v1_clock_ms(CLOCK_MONOTONIC);
    return now >= 0 && now < exchange->deadline_ms && v1_remaining(exchange->budget) > 0;
}

static size_t v1_address_size(int family) {
    if (family == AF_INET) return sizeof(struct sockaddr_in);
    if (family == AF_INET6) return sizeof(struct sockaddr_in6);
    return 0;
}

static bool v1_same_peer(const struct sockaddr_storage *a, const struct sockaddr_storage *b) {
    if (a->ss_family != b->ss_family) return false;
    if (a->ss_family == AF_INET) {
        struct sockaddr_in x, y;
        memcpy(&x, a, sizeof(x));
        memcpy(&y, b, sizeof(y));
        return x.sin_port == y.sin_port && x.sin_addr.s_addr == y.sin_addr.s_addr;
    }
    if (a->ss_family == AF_INET6) {
        struct sockaddr_in6 x, y;
        memcpy(&x, a, sizeof(x));
        memcpy(&y, b, sizeof(y));
        return x.sin6_port == y.sin6_port && !x.sin6_scope_id && !y.sin6_scope_id &&
            !memcmp(&x.sin6_addr, &y.sin6_addr, sizeof(x.sin6_addr));
    }
    return false;
}

static curl_socket_t v1_socket(void *opaque, curlsocktype purpose, struct curl_sockaddr *addr) {
    v1_exchange *exchange = opaque;
    size_t size = addr ? v1_address_size(addr->family) : 0U;
    if (!v1_exchange_active(exchange) || exchange->opened || purpose != CURLSOCKTYPE_IPCXN ||
        !size || addr->addrlen != size || addr->socktype != SOCK_STREAM ||
        (addr->protocol && addr->protocol != IPPROTO_TCP)) return CURL_SOCKET_BAD;
    struct sockaddr_storage peer = {0};
    memcpy(&peer, &addr->addr, size);
    if (!v1_same_peer(&peer, &exchange->pin)) return CURL_SOCKET_BAD;
    curl_socket_t fd = socket(addr->family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (fd != CURL_SOCKET_BAD) {
        exchange->opened = true;
        exchange->fd = fd;
    }
    return fd;
}

/* Runs after TLS verification and before any HTTP request bytes are sent. */
static int v1_prereq(void *opaque, char *remote, char *local, int remote_port, int local_port) {
    (void)remote;
    (void)local;
    (void)remote_port;
    (void)local_port;
    v1_exchange *exchange = opaque;
    struct sockaddr_storage peer = {0};
    socklen_t size = sizeof(peer);
    if (!v1_exchange_active(exchange) || !exchange->opened || exchange->verified ||
        getpeername(exchange->fd, (struct sockaddr *)&peer, &size) != 0 ||
        size != v1_address_size(peer.ss_family) || !v1_same_peer(&peer, &exchange->pin))
        return CURL_PREREQFUNC_ABORT;
    exchange->verified = true;
    return CURL_PREREQFUNC_OK;
}

static size_t v1_collect(char *data, size_t width, size_t count, void *opaque) {
    v1_exchange *exchange = opaque;
    if (!v1_exchange_active(exchange)) return 0U;
    if (width && count > SIZE_MAX / width) return 0U;
    size_t n = width * count;
    if (n > exchange->limit - exchange->body.n) {
        exchange->overflow = true;
        return 0U;
    }
    memcpy(exchange->body.s + exchange->body.n, data, n);
    exchange->body.n += n;
    exchange->body.s[exchange->body.n] = 0;
    return n;
}

static int v1_progress(void *opaque, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    return v1_exchange_active(opaque) ? 0 : 1;
}

static bool v1_target_pin(const vr_egress_target *target, const v1_budget *budget,
                           struct sockaddr_storage *pin) {
    if (target->literal) {
        *pin = target->address;
        return vr_egress_public_address(pin);
    }
    vr_catalog_addresses dns;
    if (!vr_catalog_dns_resolve(target->host, target->port, budget->cancel, &dns) ||
        dns.result != VR_CATALOG_DNS_OK || !dns.count) return false;
    struct sockaddr_storage candidates[VR_CATALOG_DNS_MAX] = {0};
    for (uint32_t i = 0; i < dns.count; ++i) {
        const vr_catalog_address *item = &dns.addresses[i];
        if (item->family == 4U) {
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(target->port)};
            memcpy(&addr.sin_addr, item->bytes, sizeof(addr.sin_addr));
            memcpy(&candidates[i], &addr, sizeof(addr));
        } else if (item->family == 6U) {
            struct sockaddr_in6 addr = {.sin6_family = AF_INET6, .sin6_port = htons(target->port)};
            memcpy(&addr.sin6_addr, item->bytes, sizeof(addr.sin6_addr));
            memcpy(&candidates[i], &addr, sizeof(addr));
        } else return false;
    }
    return vr_egress_validate_answers(target, candidates, dns.count, pin, NULL);
}

static bool v1_header_safe(const char *value, size_t length) {
    if (!value || length > 16384U || value[length] != 0) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 32U || c >= 127U) return false;
    }
    return true;
}

static bool v1_append_header(struct curl_slist **headers, const char *value) {
    struct curl_slist *next = curl_slist_append(*headers, value);
    if (!next) return false;
    *headers = next;
    return true;
}

/* Resolve and pin a single HTTPS destination. A request can carry either
 * the official Bilibili Cookie or the saved provider token. */
static void v1_fetch(const vr_egress_target *target, const bytes *cookie,
                     const vr_model_provider *model, const char *request,
                     const v1_budget *budget, bytes *response, bool *sse,
                     vr_model_result *result) {
    result->outcome = VR_MODEL_LOCAL_ERROR;
    int64_t started = v1_clock_ms(CLOCK_MONOTONIC);
    int64_t remaining = v1_remaining(budget);
    if (started < 0 || remaining <= 0 || !target->https || (cookie != NULL) == (model != NULL) ||
        (cookie && (strcmp(target->host, "member.bilibili.com") || request ||
                 !cookie->n || !v1_header_safe(cookie->s, cookie->n))) ||
        (model && (!request || (model->api_key_length &&
                   !v1_header_safe(model->api_key, model->api_key_length))))) return;
    int64_t phase_ms = cookie ? 15000 : (int64_t)(model->timeout_seconds > 120U ?
                                                120U : model->timeout_seconds) * 1000;
    if (phase_ms > remaining) phase_ms = remaining;
    if (phase_ms <= 0 || started > INT64_MAX - phase_ms) return;
    v1_exchange exchange = {.budget = budget, .deadline_ms = started + phase_ms,
                            .limit = cookie ? V1_PARTITION_LIMIT : V1_MODEL_LIMIT};
    if (!v1_target_pin(target, budget, &exchange.pin)) {
        if (v1_remaining(budget)) {
            result->outcome = VR_MODEL_TRANSPORT_ERROR;
            int64_t ended = v1_clock_ms(CLOCK_MONOTONIC);
            if (ended >= started) result->elapsed_ms = (uint64_t)(ended - started);
        }
        return;
    }
    if (!v1_exchange_active(&exchange)) {
        if (v1_remaining(budget)) {
            result->outcome = VR_MODEL_TRANSPORT_ERROR;
            result->elapsed_ms = (uint64_t)phase_ms;
        }
        return;
    }
    if (!vr_curl_runtime_init(NULL)) return;
    CURL *easy = curl_easy_init();
    struct curl_slist *pins = NULL, *headers = NULL;
    bytes authorization = {0};
    if (!easy) goto done;
    exchange.body.s = calloc(exchange.limit + 1U, 1U);
    if (!exchange.body.s) goto done;
    if (!target->literal) {
        const void *address;
        struct sockaddr_in v4 = {0};
        struct sockaddr_in6 v6 = {0};
        bool ipv6 = exchange.pin.ss_family == AF_INET6;
        if (ipv6) {
            memcpy(&v6, &exchange.pin, sizeof(v6));
            address = &v6.sin6_addr;
        } else {
            memcpy(&v4, &exchange.pin, sizeof(v4));
            address = &v4.sin_addr;
        }
        char ip[INET6_ADDRSTRLEN], resolve[VR_EGRESS_HOST_LIMIT + INET6_ADDRSTRLEN + 12U];
        if (!inet_ntop(exchange.pin.ss_family, address, ip, sizeof(ip))) goto done;
        int n = snprintf(resolve, sizeof(resolve), ipv6 ? "%s:%u:[%s]" : "%s:%u:%s",
                         target->host, (unsigned)target->port, ip);
        if (n <= 0 || (size_t)n >= sizeof(resolve) || !v1_append_header(&pins, resolve)) goto done;
    }
    if (model) {
        if (!v1_append_header(&headers, "Content-Type: application/json") ||
            !v1_append_header(&headers, "Expect:")) goto done;
        if (model->api_key_length) {
            static const char prefix[] = "Authorization: Bearer ";
            authorization.n = sizeof(prefix) - 1U + model->api_key_length;
            authorization.s = malloc(authorization.n + 1U);
            if (!authorization.s) goto done;
            memcpy(authorization.s, prefix, sizeof(prefix) - 1U);
            memcpy(authorization.s + sizeof(prefix) - 1U, model->api_key, model->api_key_length);
            authorization.s[authorization.n] = 0;
            if (!v1_append_header(&headers, authorization.s)) goto done;
        }
    }
#define BILI_V1_SET(key, value) do { if (curl_easy_setopt(easy, key, value) != CURLE_OK) goto done; } while (0)
    BILI_V1_SET(CURLOPT_URL, target->canonical_url);
    BILI_V1_SET(CURLOPT_RESOLVE, pins);
    BILI_V1_SET(CURLOPT_PROTOCOLS_STR, "https");
    BILI_V1_SET(CURLOPT_PROXY, "");
    BILI_V1_SET(CURLOPT_NOPROXY, "*");
    BILI_V1_SET(CURLOPT_FOLLOWLOCATION, 0L);
    BILI_V1_SET(CURLOPT_NETRC, (long)CURL_NETRC_IGNORED);
    BILI_V1_SET(CURLOPT_SSL_VERIFYPEER, 1L);
    BILI_V1_SET(CURLOPT_SSL_VERIFYHOST, 2L);
    BILI_V1_SET(CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    BILI_V1_SET(CURLOPT_NOSIGNAL, 1L);
    BILI_V1_SET(CURLOPT_USERAGENT, "videoroll/0.1");
    BILI_V1_SET(CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    BILI_V1_SET(CURLOPT_FRESH_CONNECT, 1L);
    BILI_V1_SET(CURLOPT_FORBID_REUSE, 1L);
    BILI_V1_SET(CURLOPT_OPENSOCKETFUNCTION, v1_socket);
    BILI_V1_SET(CURLOPT_OPENSOCKETDATA, &exchange);
    BILI_V1_SET(CURLOPT_PREREQFUNCTION, v1_prereq);
    BILI_V1_SET(CURLOPT_PREREQDATA, &exchange);
    BILI_V1_SET(CURLOPT_NOPROGRESS, 0L);
    BILI_V1_SET(CURLOPT_XFERINFOFUNCTION, v1_progress);
    BILI_V1_SET(CURLOPT_XFERINFODATA, &exchange);
    BILI_V1_SET(CURLOPT_WRITEFUNCTION, v1_collect);
    BILI_V1_SET(CURLOPT_WRITEDATA, &exchange);
    BILI_V1_SET(CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)exchange.limit);
    if (cookie) {
        BILI_V1_SET(CURLOPT_HTTPGET, 1L);
        BILI_V1_SET(CURLOPT_COOKIE, cookie->s);
    } else {
        BILI_V1_SET(CURLOPT_HTTPHEADER, headers);
        BILI_V1_SET(CURLOPT_POST, 1L);
        BILI_V1_SET(CURLOPT_POSTFIELDS, request);
        BILI_V1_SET(CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(request));
    }
    int64_t now = v1_clock_ms(CLOCK_MONOTONIC);
    if (now < 0 || now >= exchange.deadline_ms || !v1_remaining(budget)) goto done;
    long timeout = (long)(exchange.deadline_ms - now);
    BILI_V1_SET(CURLOPT_TIMEOUT_MS, timeout);
    BILI_V1_SET(CURLOPT_CONNECTTIMEOUT_MS, timeout);
#undef BILI_V1_SET
    CURLcode outcome = curl_easy_perform(easy);
    int64_t ended = v1_clock_ms(CLOCK_MONOTONIC);
    if (ended >= started) result->elapsed_ms = (uint64_t)(ended - started);
    if (!v1_remaining(budget)) {
        result->outcome = VR_MODEL_CANCELED;
        goto done;
    }
    (void)curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &result->status);
    /* Match ai_usage::chat_json_inner: a known non-2xx status wins before
     * inspecting the response body, including its size. This keeps usage
     * classification stable when an error page is unusually large. */
    if (exchange.verified && result->status >= 100 &&
        (result->status < 200 || result->status >= 300)) {
        result->outcome = VR_MODEL_HTTP_ERROR;
    } else if (exchange.verified && (exchange.overflow || outcome == CURLE_FILESIZE_EXCEEDED)) {
        result->outcome = VR_MODEL_OVERSIZED;
        result->oversized_declared = outcome == CURLE_FILESIZE_EXCEEDED;
    } else if (outcome == CURLE_OK && exchange.verified) {
        if (result->status < 200 || result->status >= 300) result->outcome = VR_MODEL_HTTP_ERROR;
        else {
            result->outcome = VR_MODEL_SUCCESS;
            if (sse) {
                char *type = NULL;
                *sse = curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &type) == CURLE_OK &&
                    type && strcasestr(type, "text/event-stream") != NULL;
            }
            *response = exchange.body;
            exchange.body = (bytes){0};
        }
    } else {
        switch (outcome) {
            case CURLE_OPERATION_TIMEDOUT:
            case CURLE_COULDNT_CONNECT:
            case CURLE_SSL_CONNECT_ERROR:
            case CURLE_PEER_FAILED_VERIFICATION:
            case CURLE_SEND_ERROR:
                result->outcome = VR_MODEL_TRANSPORT_ERROR;
                break;
            case CURLE_ABORTED_BY_CALLBACK:
                if (ended >= exchange.deadline_ms) result->outcome = VR_MODEL_TRANSPORT_ERROR;
                break;
            case CURLE_WRITE_ERROR:
            case CURLE_GOT_NOTHING:
            case CURLE_PARTIAL_FILE:
            case CURLE_RECV_ERROR:
                result->outcome = VR_MODEL_READ_ERROR;
                break;
            default:
                break;
        }
    }
done:
    if (easy) curl_easy_cleanup(easy);
    for (struct curl_slist *header = headers; header; header = header->next)
        vr_crypto_clear(header->data, strlen(header->data));
    curl_slist_free_all(headers);
    curl_slist_free_all(pins);
    v1_clear(&exchange.body);
    v1_clear(&authorization);
}

typedef struct {
    const char *value;
    size_t length;
} v1_secret;

static bool v1_no_secret_in(const char *text, size_t length, const v1_secret *secrets, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (secrets[i].length <= length && memmem(text, length, secrets[i].value, secrets[i].length))
            return false;
    }
    return true;
}

static bool v1_json_has_no_secrets(yyjson_val *node, const v1_secret *secrets, size_t count, unsigned depth) {
    if (depth >= 128U) return false;
    if (yyjson_is_str(node))
        return v1_no_secret_in(yyjson_get_str(node), yyjson_get_len(node), secrets, count);
    size_t i, n;
    yyjson_val *key, *value;
    if (yyjson_is_obj(node)) {
        yyjson_obj_foreach(node, i, n, key, value) {
            if (!v1_json_has_no_secrets(key, secrets, count, depth + 1U) ||
                !v1_json_has_no_secrets(value, secrets, count, depth + 1U)) return false;
        }
    } else if (yyjson_is_arr(node)) {
        yyjson_arr_foreach(node, i, n, value) {
            if (!v1_json_has_no_secrets(value, secrets, count, depth + 1U)) return false;
        }
    }
    return true;
}

static bool v1_json_safe(const char *raw, size_t length, const v1_secret *secrets, size_t count) {
    if (!count) return true;
    yyjson_doc *doc = yyjson_read(raw, length, 0);
    bool ok = doc && v1_json_has_no_secrets(yyjson_doc_get_root(doc), secrets, count, 0U);
    yyjson_doc_free(doc);
    return ok;
}

/* A response can contain attacker-controlled strings. Ensure a literal
 * reflection of a Bilibili credential never reaches the model or API. */
static bool v1_cookie_secrets(const bytes *cookie, v1_secret secrets[], size_t cap, size_t *count) {
    if (!cap || !v1_header_safe(cookie->s, cookie->n) || !cookie->n) return false;
    secrets[0] = (v1_secret){cookie->s, cookie->n};
    *count = 1U;
    for (size_t start = 0; start < cookie->n;) {
        size_t end = start;
        while (end < cookie->n && cookie->s[end] != ';') ++end;
        const char *eq = memchr(cookie->s + start, '=', end - start);
        if (eq) {
            const char *value = eq + 1;
            const char *tail = cookie->s + end;
            while (value < tail && *value == ' ') ++value;
            while (value < tail && tail[-1] == ' ') --tail;
            const char *name = cookie->s + start;
            const char *name_end = eq;
            while (name < name_end && *name == ' ') ++name;
            while (name < name_end && name_end[-1] == ' ') --name_end;
            size_t name_length = (size_t)(name_end - name);
            bool auth = (name_length == 8U && !memcmp(name, "SESSDATA", 8U)) ||
                        (name_length == 8U && !memcmp(name, "bili_jct", 8U));
            /* Short preference cookies commonly contain a digit or flag. */
            if (value < tail && (auth || (size_t)(tail - value) >= 12U)) {
                if (*count == cap) return false;
                secrets[(*count)++] = (v1_secret){value, (size_t)(tail - value)};
            }
        }
        start = end + 1U;
    }
    return true;
}

int vr_bili_recommend_v1(vr_db_pool *db, const char *body, size_t length,
    const atomic_bool *cancel, const atomic_bool *stopping, int64_t deadline_ms,
    char **response, bool *plain_error, vr_error *error) {
    if (!db || !body || !cancel || !stopping || !response || !plain_error || !error) return 500;
    *response = NULL;
    *plain_error = false;
    vr_error_clear(error);
    v1_budget budget = {cancel, stopping, deadline_ms};
    if (!v1_remaining(&budget)) return fail(error, 503, "Bilibili recommendation interrupted");
    input in = {0};
    bytes cookie = {0}, summary = {0}, partitions = {0}, reply = {0};
    vr_model_provider model = {0};
    vr_model_result metadata = {0}, answer = {0};
    vr_egress_target official, provider;
    vr_bili_type_context *context = NULL;
    char *request = NULL;
    v1_secret secrets[130];
    size_t count = 0;
    bool sse = false;

    int status = parse_input(body, length, &in, plain_error, error);
    if (status != 200) goto done;
    if (!vr_bilibili_cookie_header(db, &cookie.s, &cookie.n, error)) {
        status = v1_status(error);
        goto done;
    }
    if (!cookie.n) {
        status = fail(error, 400, "bilibili cookie is not set");
        goto done;
    }
    v1_clear(&cookie);
    status = v1_model_snapshot(db, &in, &budget, &model, &summary, error);
    if (status != 200) goto done;
    const bytes *text = summary.n ? &summary : &in.text;
    size_t offset, trimmed;
    if (!text->s || !vr_management_trim_unicode_space(text->s, text->n, &offset, &trimmed) || !trimmed) {
        status = fail(error, 400, "missing text (and no task summary found)");
        goto done;
    }
    if (!vr_egress_target_candidate(model.endpoint, strlen(model.endpoint), &provider, NULL) || !provider.https) {
        status = fail(error, 400, "Bilibili recommendation model requires a public HTTPS endpoint on port 443");
        goto done;
    }

    if (!v1_remaining(&budget)) goto done;
    if (!vr_bilibili_cookie_header(db, &cookie.s, &cookie.n, error)) {
        status = v1_status(error);
        goto done;
    }
    if (!cookie.n) {
        status = fail(error, 400, "Bilibili Cookie is missing");
        goto done;
    }
    if (!v1_cookie_secrets(&cookie, secrets, 129U, &count)) {
        status = fail(error, 400, "invalid stored Bilibili Cookie");
        goto done;
    }
    status = 500;
    int64_t ts = v1_clock_ms(CLOCK_REALTIME);
    char url[128];
    int n = ts < 0 ? -1 : snprintf(url, sizeof(url),
        "https://member.bilibili.com/x/vupre/web/archive/pre?ts=%" PRId64, ts);
    if (n <= 0 || (size_t)n >= sizeof(url) ||
        !vr_egress_target_candidate(url, (size_t)n, &official, NULL)) goto done;
    v1_secret key = {model.api_key, model.api_key_length};
    if (!v1_no_secret_in(provider.canonical_url, strlen(provider.canonical_url), secrets, count) ||
        (key.length && (!v1_no_secret_in(model.api_key, model.api_key_length, secrets, count) ||
                        !v1_no_secret_in(provider.canonical_url, strlen(provider.canonical_url), &key, 1U) ||
                        !v1_no_secret_in(cookie.s, cookie.n, &key, 1U)))) {
        status = fail(error, 400, "Bilibili credential overlaps model settings");
        goto done;
    }
    v1_fetch(&official, &cookie, NULL, NULL, &budget, &partitions, NULL, &metadata);
    if (metadata.outcome != VR_MODEL_SUCCESS) {
        status = metadata.outcome == VR_MODEL_OVERSIZED ?
            fail(error, 502, "Bilibili metadata response too large") :
            fail(error, 502, "Bilibili metadata service rejected the request");
        goto done;
    }
    if (!v1_json_safe(partitions.s, partitions.n, secrets, count)) {
        status = fail(error, 502, "Bilibili partition response was invalid");
        goto done;
    }
    if (key.length) secrets[count++] = key;
    vr_bili_type_model resolved = {model.model, model.api_type, model.fast_mode, model.reasoning_effort,
                                   model.max_output_tokens != 0, model.max_output_tokens};
    if (!vr_bili_type_prepare(partitions.s, partitions.n, summary.s, summary.n, in.text.s, in.text.n,
                              &resolved, &context, &request, error)) {
        status = v1_status(error);
        goto done;
    }
    if (!v1_json_safe(request, strlen(request), secrets, count)) {
        status = fail(error, 400, "Bilibili recommendation input contains a stored credential");
        goto done;
    }
    v1_clear(&partitions);
    v1_fetch(&provider, NULL, &model, request, &budget, &reply, &sse, &answer);
    if (answer.outcome == VR_MODEL_SUCCESS &&
        !vr_model_decode_chat(reply.s, reply.n, sse, V1_MODEL_LIMIT, &answer.envelope, error)) {
        if (error->code == VR_ERROR_OUT_OF_MEMORY) goto done;
        answer.outcome = VR_MODEL_INVALID_JSON;
    }
    if (!v1_remaining(&budget)) goto done;
    if (answer.outcome != VR_MODEL_LOCAL_ERROR && answer.outcome != VR_MODEL_CANCELED &&
        v1_no_secret_in(provider.canonical_url, strlen(provider.canonical_url), secrets, count) &&
        v1_no_secret_in(model.model, strlen(model.model), secrets, count)) {
        vr_error ignored = {0};
        (void)vr_model_usage_record(db, provider.canonical_url, model.model, "bilibili_type_recommend",
            in.task[0] ? in.task : NULL, &answer, &ignored);
    }
    const char *content = NULL;
    size_t content_length = 0;
    bool available = answer.outcome == VR_MODEL_SUCCESS;
    if (available) {
        yyjson_val *root = yyjson_doc_get_root(answer.envelope);
        yyjson_val *message = yyjson_obj_get(yyjson_arr_get(yyjson_obj_get(root, "choices"), 0), "message");
        yyjson_val *value = yyjson_obj_get(message, "content");
        content = yyjson_get_str(value);
        content_length = yyjson_get_len(value);
    }
    if (!vr_bili_type_choose(context, available, content, content_length, response, error)) goto done;
    if (!v1_json_safe(*response, strlen(*response), secrets, count)) {
        status = fail(error, 502, "AI recommendation response was invalid");
        goto done;
    }
    status = 200;
done:
    if (!v1_remaining(&budget)) status = fail(error, 503, "Bilibili recommendation interrupted");
    if (status == 500) (void)fail(error, 500, "Bilibili recommendation failed");
    if (status != 200 && *response) {
        vr_secret_compat_free(*response, strlen(*response));
        *response = NULL;
    }
    if (request) vr_secret_compat_free(request, strlen(request));
    vr_bili_type_context_free(context);
    yyjson_doc_free(answer.envelope);
    v1_clear(&partitions);
    v1_clear(&reply);
    v1_clear(&cookie);
    v1_clear(&summary);
    v1_clear(&in.text);
    vr_model_provider_clear(&model);
    return status;
}
