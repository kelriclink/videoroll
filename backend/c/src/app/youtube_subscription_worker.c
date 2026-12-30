#define _POSIX_C_SOURCE 200809L
#include "youtube_subscription_worker.h"
#include "../services/youtube_subscription_startup.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Dedicated process: no other child reaper or signal owner. */
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "subscription stop must be signal-safe");
static atomic_bool stopping;

static void request_stop(int signo) {
    (void)signo;
    atomic_store(&stopping, true);
}

static bool install_stop(void) {
    struct sigaction action = {.sa_handler = request_stop};
    sigset_t signals;
    return !sigemptyset(&action.sa_mask) && !sigemptyset(&signals) &&
           !sigaddset(&signals, SIGINT) && !sigaddset(&signals, SIGTERM) &&
           !sigaction(SIGINT, &action, NULL) && !sigaction(SIGTERM, &action, NULL) &&
           !sigprocmask(SIG_UNBLOCK, &signals, NULL);
}

static bool decimal(const char *text, bool sign) {
    if (!text) return false;
    if (*text == '+' || (sign && *text == '-')) ++text;
    return *text && strspn(text, "0123456789") == strlen(text);
}

static uint64_t interval_seconds(void) {
    const char *raw = getenv("YOUTUBE_SOURCE_SCAN_TICK_SECONDS");
    if (!decimal(raw, false)) return 30;
    errno = 0;
    uintmax_t value = strtoumax(raw, NULL, 10);
    if (errno || value > UINT64_MAX) return 30;
    return value < 15 ? 15 : (uint64_t)value;
}

static bool delay_after_scan(uint64_t seconds) {
    /* Relative, never anchored to tick start. Bound stop latency to one second
     * and avoid time_t overflow even for the maximum unsigned setting. */
    while (seconds && !atomic_load(&stopping)) {
        struct timespec remaining = {.tv_sec = 1};
        --seconds;
        int rc;
        do {
            rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &remaining, &remaining);
        } while (rc == EINTR && !atomic_load(&stopping));
        if (rc && rc != EINTR) return false;
    }
    return true;
}

static int64_t ttl_seconds(void) {
    const char *raw = getenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS");
    if (!decimal(raw, true)) return 900;
    errno = 0;
    intmax_t value = strtoimax(raw, NULL, 10);
    if (errno || value < INT64_MIN || value > INT64_MAX) return 900;
    return value < 60 ? 60 : (int64_t)value;
}

/* Each provider consumes exactly one intent. A confirmed failure may
 * advance to the next tab or RSS; a held attempt must never be replayed. */
static vr_youtube_subscription_finish_outcome scan_claim(vr_subscription_worker *worker,
        vr_youtube_subscription_due *claim, vr_error *error) {
    vr_youtube_subscription_intent intent;
    if (!vr_subscription_worker_view(worker, claim, &intent) || intent.phase != VR_SUB_PRIMARY)
        return VR_SUB_FINISH_HELD;
    while (intent.phase == VR_SUB_PRIMARY || intent.phase == VR_SUB_SHORTS || intent.phase == VR_SUB_RSS) {
        vr_youtube_subscription_phase phase = intent.phase;
        vr_source_provider_outcome result = phase == VR_SUB_RSS
            ? vr_subscription_worker_execute_direct_rss(worker, claim, error)
            : vr_subscription_worker_execute_direct_flat(worker, claim, error);
        if ((result != VR_SOURCE_PROVIDER_OK && result != VR_SOURCE_PROVIDER_FAILED) ||
            !vr_subscription_worker_view(worker, claim, &intent) || intent.phase <= phase)
            return VR_SUB_FINISH_HELD;
    }
    if (intent.phase != VR_SUB_FEED_READY && intent.phase != VR_SUB_FEED_FAILED)
        return VR_SUB_FINISH_HELD;
    char *report = NULL;
    size_t length = 0;
    vr_youtube_subscription_finish_outcome result =
        vr_subscription_worker_finish(worker, claim, &report, &length, error);
    free(report);
    return result;
}

static bool scan_due(vr_subscription_worker *worker, int64_t ttl, size_t *completed) {
    vr_error error = {0};
    vr_youtube_subscription_ids ids = {0};
    vr_subscription_scope_result scope = vr_subscription_worker_list_direct(worker, &ids, &error);
    bool ok = scope == VR_SUB_SCOPE_PAUSED || scope == VR_SUB_SCOPE_SKIPPED;
    if (scope != VR_SUB_SCOPE_READY) goto done;
    for (size_t i = 0; i < ids.count; ++i) {
        vr_youtube_subscription_due *claim = NULL;
        scope = vr_subscription_worker_claim_direct_flat(worker, ids.ids[i], ttl, &claim, &error);
        if (scope == VR_SUB_SCOPE_PAUSED) break;
        if (scope == VR_SUB_SCOPE_SKIPPED) continue;
        if (scope != VR_SUB_SCOPE_READY) goto done;
        vr_youtube_subscription_finish_outcome result = scan_claim(worker, claim, &error);
        vr_youtube_subscription_free(claim); /* memory only, never release an uncertain lease */
        if (result == VR_SUB_FINISH_SUCCEEDED) ++*completed;
        else if (result != VR_SUB_FINISH_FAILED) goto done;
    }
    ok = true;
done:
    vr_youtube_subscription_ids_clear(&ids);
    return ok && !atomic_load(&stopping);
}

static int report_count(size_t completed) {
    if (printf("source_scans_completed=%zu\n", completed) < 0 || fflush(stdout)) {
        fprintf(stderr, "subscription scanner: report failed; do not replay committed work\n");
        return 1;
    }
    return 0;
}

int vr_youtube_subscription_worker_main(bool once) {
    vr_config config;
    vr_error error = {0};
    if (!vr_config_load(&config, &error)) {
        fprintf(stderr, "subscription scanner: invalid configuration\n");
        return 2;
    }
    if (!config.source_scanner_enabled) {
        if (once) return report_count(0);
        fprintf(stderr, "youtube-subscription-worker: require VIDEOROLL_V2_SOURCE_SCANNER=true\n");
        return 2;
    }
    const char *gate = getenv("VIDEOROLL_C_ENABLE_DIRECT_SUBSCRIPTIONS");
    const char *path = config.download_binary;
    int64_t ttl = ttl_seconds();
    struct stat info;
    if (!gate || strcmp(gate, "true") || ttl > 3600 || !path || path[0] != '/' ||
        stat(path, &info) || !S_ISREG(info.st_mode) || access(path, X_OK)) {
        fprintf(stderr, "subscription scanner: require VIDEOROLL_C_ENABLE_DIRECT_SUBSCRIPTIONS=true, "
                        "absolute executable VIDEOROLL_V2_YT_DLP and TTL <= 3600\n");
        return 2;
    }

    vr_db_pool *db = NULL;
    vr_db_result *settings = NULL;
    vr_subscription_worker *worker = NULL;
    bool ok = install_stop() && !atomic_load(&stopping) &&
        vr_db_pool_open(config.database_url, 1, 5, &db, &error) &&
        vr_db_query_params(db, "SET row_security=off", 0, NULL, &settings, &error);
    vr_db_result_free(settings);
    if (ok) worker = vr_subscription_worker_create(db, &config, &stopping, &error);
    ok = worker != NULL;
    const uint64_t interval = interval_seconds();
    while (ok) {
        size_t completed = 0;
        ok = scan_due(worker, ttl, &completed) && report_count(completed) == 0;
        if (!ok || once) break;
        ok = delay_after_scan(interval);
        if (atomic_load(&stopping)) break;
    }
    vr_subscription_worker_destroy(worker);
    vr_db_pool_close(db);
    if (!ok) {
        fprintf(stderr, "subscription scanner: stopped or held; inspect durable state before retry\n");
        return 1;
    }
    return 0;
}
