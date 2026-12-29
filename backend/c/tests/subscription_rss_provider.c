#define _POSIX_C_SOURCE 200809L
#include "../src/services/subscription_rss_provider.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct vr_db_pool { struct vr_db_result *row; unsigned reads; };
struct vr_db_result { const char *document; };

/* Only these settings calls are faked; actual selection, transfer and
 * parser are linked from the normal implementation. No libpq is linked. */
bool vr_db_query_params(vr_db_pool *pool, const char *sql, int count, const char *const args[],
    vr_db_result **result, vr_error *e) {
    assert(!strcmp(sql, "SELECT value_json::text FROM app_settings WHERE key=$1"));
    assert(pool && count == 1 && !strcmp(args[0], "youtube.settings") && result && !*result);
    (void)e; *result = pool->row; ++pool->reads; return true;
}
bool vr_db_transaction_query(vr_db_transaction *t, const char *s, int n, const char *const p[],
    vr_db_result **out, vr_error *e) {
    (void)t; (void)s; (void)n; (void)p; (void)out; (void)e;
    assert(!"unexpected DB transaction"); return false;
}
size_t vr_db_result_rows(const vr_db_result *r) { return r && r->document ? 1 : 0; }
void vr_db_result_free(vr_db_result *r) { (void)r; }
bool vr_db_result_is_null(const vr_db_result *r, size_t row, size_t col) {
    assert(!row && !col); return !r || !r->document;
}
const char *vr_db_result_value(const vr_db_result *r, size_t row, size_t col, size_t *n) {
    assert(r && r->document && !row && !col); *n = strlen(r->document); return r->document;
}

static void *cancel_soon(void *opaque) {
    const struct timespec delay = {.tv_nsec = 200000000};
    assert(nanosleep(&delay, NULL) == 0);
    atomic_store((atomic_bool *)opaque, true);
    return NULL;
}

static int64_t ms(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    unsigned port = (unsigned)strtoul(argv[1], NULL, 10);
    const char *mode = argv[2];
    char proxy[128], document[256];
    snprintf(proxy, sizeof(proxy), "http://127.0.0.1:%u", port);
    snprintf(document, sizeof(document), "{\"proxy\":\" %s \" ,\"cookies_enabled\":false,\"cookies_txt_enc\":\"unused-fake\"}", proxy);
    vr_db_result row = {.document = document};
    struct vr_db_pool db = {.row = &row};
    vr_config config = {.youtube_proxy = "http://127.0.0.1:1"};
    vr_error error = {0};
    vr_subscription_rss_provider *provider = NULL;
    if (!strcmp(mode, "rejected-settings")) {
        static const char *const rejected[] = {
            "{\"proxy\":\"\"}", "{\"proxy\":23}",
            "{\"proxy\":\"http://localhost:1\"}", "{\"proxy\":\"http://127.0.0.2:1\"}",
            "{\"proxy\":\"http://127.1:1\"}", "{\"proxy\":\"https://127.0.0.1:1\"}",
            "{\"proxy\":\"http://untrusted.invalid:3128\"}",
            "{\"proxy\":\"http://127.0.0.1:1\"}",
        };
        for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
            row.document = rejected[i];
            assert(!vr_subscription_rss_provider_init(&provider, &config, &db, port, &error) && !provider);
        }
        snprintf(document, sizeof(document), "{\"proxy\":\"%s\",\"cookies_enabled\":true}", proxy);
        row.document = document;
        assert(!vr_subscription_rss_provider_init(&provider, &config, &db, port, &error) && !provider);
        snprintf(document, sizeof(document), "{\"proxy\":\"%s\",\"compatibility_mode_enabled\":true}", proxy);
        assert(!vr_subscription_rss_provider_init(&provider, &config, &db, port, &error) && !provider);
        snprintf(document, sizeof(document), "{\"proxy\":\"%s\",\"cookies_txt_enc\":\"unused-fake\"}", proxy);
        assert(!vr_subscription_rss_provider_init(&provider, &config, &db, port, &error) && !provider);
        snprintf(document, sizeof(document), "{\"proxy\":\"%s\",\"cookies_enabled\":null}", proxy);
        assert(!vr_subscription_rss_provider_init(&provider, &config, &db, port, &error) && !provider);
        assert(!vr_subscription_rss_provider_init(&provider, &config, &db, 0, &error) && !provider);
        return 0;
    }
    if (!strcmp(mode, "playlist")) { row.document = "{}"; config.youtube_proxy = proxy; }
    assert(vr_subscription_rss_provider_init(&provider, &config, &db, port, &error));
    vr_youtube_subscription_intent intent = {
        .phase = VR_SUB_RSS, .canonical_type = "channel", .canonical_id = "fixturechannelA",
        .derived_url = "https://www.youtube.com/feeds/videos.xml?channel_id=fixturechannelA",
    };
    if (!strcmp(mode, "playlist")) {
        strcpy(intent.canonical_type, "playlist");
        strcpy(intent.canonical_id, "fixture_playlist_A");
        strcpy(intent.derived_url, "https://www.youtube.com/feeds/videos.xml?playlist_id=fixture_playlist_A");
    }
    if (!strcmp(mode, "foreign-target")) strcpy(intent.derived_url, "https://example.invalid/");
    if (!strcmp(mode, "wrong-id")) strcpy(intent.canonical_id, "fixturechannelA&x");
    if (!strcmp(mode, "unterminated-target")) memset(intent.derived_url, 'x', sizeof(intent.derived_url));
    if (!strcmp(mode, "flat")) intent.phase = VR_SUB_PRIMARY;
    atomic_bool cancel = !strcmp(mode, "pre-cancel");
    pthread_t thread;
    bool during = !strcmp(mode, "cancel");
    if (during) assert(!pthread_create(&thread, NULL, cancel_soon, &cancel));
    vr_source_provider_feed feed = {0};
    int64_t start = ms();
    vr_source_provider_outcome got = vr_subscription_rss_provider_read(provider, &intent, &cancel, &feed, &error);
    int64_t elapsed = ms() - start;
    printf("%s outcome=%d elapsed_ms=%lld\n", mode, got, (long long)elapsed);
    if (during) assert(!pthread_join(thread, NULL));
    if (!strcmp(mode, "channel") || !strcmp(mode, "playlist") || !strcmp(mode, "chunked") ||
        !strcmp(mode, "other-success")) {
        assert(got == VR_SOURCE_PROVIDER_OK && !error.code && feed.count == 1);
        assert(!strcmp(feed.items[0].id, "fixture0001") && feed.items[0].has_date &&
            feed.items[0].epoch == 1735776000 && !feed.items[0].nanoseconds);
    } else if (!strcmp(mode, "empty-atom")) {
        assert(got == VR_SOURCE_PROVIDER_OK && !error.code && !feed.items && !feed.count);
    } else {
        assert(!feed.items && !feed.count && error.code == VR_ERROR_UNAVAILABLE);
        if (!strcmp(mode, "origin-error") || !strcmp(mode, "bad-xml") || !strcmp(mode, "no-content"))
            assert(got == VR_SOURCE_PROVIDER_FAILED);
        else assert(got == VR_SOURCE_PROVIDER_HELD);
    }
    if (!strcmp(mode, "timeout")) assert(elapsed >= 7500 && elapsed <= 9500);
    if (during) assert(elapsed <= 2500);
    assert(db.reads == 1);
    vr_source_provider_feed_clear(&feed);
    vr_subscription_rss_provider_free(provider);
    return 0;
}
