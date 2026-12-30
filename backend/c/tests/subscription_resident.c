#define _POSIX_C_SOURCE 200809L
#include "../src/services/subscription_resident.h"
#include <curl/curl.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const sources[] = {"00000000-0000-4000-8000-000000000001"};
struct mock { unsigned port; unsigned reads; unsigned char body[4096]; size_t n; };
static size_t append(char *p, size_t size, size_t n, void *opaque) {
    struct mock *m = opaque;
    if (size != 1 || n > sizeof(m->body) - m->n) return 0;
    memcpy(m->body + m->n, p, n); m->n += n; return n;
}
static bool deliver(void *opaque, const char *uuid, vr_youtube_subscription_phase phase,
        const atomic_bool *cancel, vr_source_provider_delivery *out, vr_error *e) {
    (void)e;
    struct mock *m = opaque;
    assert(!strcmp(uuid, sources[0]) && phase < VR_SUB_FEED_READY);
    if (cancel && atomic_load(cancel)) return false;
    static const char *const paths[] = {"primary", "shorts", "rss"};
    char url[100];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/%s", m->port, paths[phase]);
    CURL *c = curl_easy_init();
    assert(c);
    m->n = 0; ++m->reads;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http");
    curl_easy_setopt(c, CURLOPT_PROXY, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, append);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, m);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(c);
    out->kind = phase == VR_SUB_RSS ? VR_SOURCE_PROVIDER_RSS : VR_SOURCE_PROVIDER_FLAT;
    if (rc != CURLE_OK || status != 200) return true;
    out->transfer_completed = true;
    out->http_status = out->kind == VR_SOURCE_PROVIDER_RSS ? 200 : 0;
    out->body = m->body; out->body_length = m->n;
    return true;
}

int main(int argc, char **argv) {
    assert((argc == 3 || argc == 4) && curl_global_init(CURL_GLOBAL_DEFAULT) == 0);
    struct mock mock = {.port=(unsigned)strtoul(argv[2], NULL, 10)};
    vr_db_pool *db = NULL, *locks = NULL;
    vr_error e = {0};
    vr_subscription_resident_options o = {
        .gate={true, true}, .source_uuids=sources, .source_count=1, .tick_seconds=1,
        .failure_cooldown_seconds=60, .deliver=deliver, .opaque=&mock};
    vr_subscription_resident_summary s;
    bool ok = vr_db_pool_open(argv[1], 1, 2, &db, &e) && vr_db_pool_open(argv[1], 1, 2, &locks, &e);
    vr_db_pool *other = NULL;
    vr_db_transaction *held = NULL;
    if (ok && argc == 4) {
        vr_db_result *result = NULL;
        ok = vr_db_pool_open(argv[1], 1, 2, &other, &e) && vr_db_transaction_begin(other, &held, &e) &&
            vr_db_transaction_query(held,
                "SELECT pg_advisory_xact_lock(hashtextextended('vr:subscription:resident:'||$1::uuid::text,0))",
                1, sources, &result, &e);
        vr_db_result_free(result);
    }
    if (ok) ok = vr_subscription_resident_round(db, locks, &o, NULL, &s, &e);
    if (held) vr_db_transaction_rollback(held);
    vr_db_pool_close(other);
    if (ok) printf("%zu %zu %zu %zu %zu %d %u\n", s.eligible, s.busy, s.cooling, s.succeeded, s.failed, s.paused, mock.reads);
    else fprintf(stderr, "%s\n", e.message);
    vr_db_pool_close(locks); vr_db_pool_close(db); curl_global_cleanup();
    return ok ? 0 : 1;
}
