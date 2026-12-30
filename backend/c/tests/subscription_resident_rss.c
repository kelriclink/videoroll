#define _POSIX_C_SOURCE 200809L
#include "../src/services/subscription_resident.h"
#include <assert.h>
#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const source_ids[] = {"00000000-0000-4000-8000-000000000001"};
static atomic_bool cancelled;
static sigset_t signals;

static void *signal_wait(void *unused) {
    (void)unused;
    int received;
    assert(sigwait(&signals, &received) == 0 && received == SIGTERM);
    atomic_store(&cancelled, true);
    return NULL;
}

/* Unsuccessful synthetic flat events only: no process or socket. */
static bool flat(void *opaque, const char *uuid, vr_youtube_subscription_phase phase,
        const atomic_bool *cancel, vr_source_provider_delivery *out, vr_error *e) {
    (void)e;
    assert(!strcmp(uuid, source_ids[0]) && phase < VR_SUB_RSS);
    if (atomic_load(cancel)) return false;
    ++*(unsigned *)opaque;
    *out = (vr_source_provider_delivery){.kind=VR_SOURCE_PROVIDER_FLAT,
        .transfer_completed=true, .process_exit_code=1};
    return true;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    char *end = NULL;
    unsigned long port = strtoul(argv[2], &end, 10);
    assert(!*end && port > 0 && port <= 65535);
    char proxy[32];
    assert(snprintf(proxy, sizeof(proxy), "http://127.0.0.1:%lu", port) > 0);
    const vr_config config = {.youtube_proxy=proxy};
    assert(sigemptyset(&signals) == 0 && sigaddset(&signals, SIGTERM) == 0);
    assert(pthread_sigmask(SIG_BLOCK, &signals, NULL) == 0);
    pthread_t waiter;
    assert(pthread_create(&waiter, NULL, signal_wait, NULL) == 0);
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    vr_db_pool *db = NULL, *locks = NULL;
    vr_error e = {0};
    unsigned flat_calls = 0;
    const vr_subscription_resident_options o = {
        .gate={true, true}, .source_uuids=source_ids, .source_count=1, .tick_seconds=1,
        .failure_cooldown_seconds=60, .deliver=flat, .opaque=&flat_calls,
        .rss_fixture_config=&config, .rss_fixture_proxy_port=(unsigned)port};
    if (!vr_db_pool_open(argv[1], 1, 2, &db, &e) || !vr_db_pool_open(argv[1], 1, 2, &locks, &e)) {
        fprintf(stderr, "fixture DB not open\n");
        vr_db_pool_close(locks);
        vr_db_pool_close(db);
        return 2;
    }
    /* Same process and options can execute another round after a DB edit. */
    for (int ch; (ch = getchar()) != EOF; ) {
        assert(ch == 'r');
        flat_calls = 0;
        vr_subscription_resident_summary s = {0};
        bool ok = vr_subscription_resident_round(db, locks, &o, &cancelled, &s, &e);
        printf("%d %zu %zu %zu %zu %zu %zu %d %u\n", ok, s.eligible, s.busy, s.cooling,
            s.skipped, s.succeeded, s.failed, s.paused, flat_calls);
        fflush(stdout);
        if (!ok) {
            fprintf(stderr, "%s\n", e.message);
            break;
        }
    }
    if (!atomic_load(&cancelled)) (void)pthread_kill(waiter, SIGTERM);
    assert(pthread_join(waiter, NULL) == 0);
    vr_db_pool_close(locks);
    vr_db_pool_close(db);
    curl_global_cleanup();
    return 0;
}
