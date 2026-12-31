#define _POSIX_C_SOURCE 200809L
#include "download_worker.h"
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/download_reuse.h"
#include "videoroll/download_runtime.h"
#include "videoroll/render_dispatch.h"
#include "../services/dubbing_worker.h"
#include "../services/dubbing_skip.h"
#include "videoroll/render_recovery.h"
#include "videoroll/subtitle_external.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

static volatile sig_atomic_t stopping;

static void request_stop(int signo) {
    (void)signo;
    stopping = 1;
}

/* Atomically unblock termination while sleeping. Never pass a blocked
 * signal mask to a spawned downloader or interfere with its supervision. */
static bool wait_for_work(unsigned int seconds, const sigset_t *stop_signals) {
    sigset_t previous;
    if (sigprocmask(SIG_BLOCK, stop_signals, &previous) != 0) return false;
    bool okay = true;
    if (!stopping) {
        const struct timespec delay = {.tv_sec = (time_t)seconds};
        okay = pselect(0, NULL, NULL, NULL, &delay, &previous) >= 0 || errno == EINTR;
    }
    return sigprocmask(SIG_SETMASK, &previous, NULL) == 0 && okay;
}

int vr_media_worker_main(vr_media_role worker) {
    const bool render = worker == VR_MEDIA_RENDER;
    const bool dubbing = worker == VR_MEDIA_DUBBING;
    const char *role = dubbing ? "dubbing-worker" : render ? "render-worker" : worker == VR_MEDIA_SUBTITLE ? "subtitle-worker" : "download-worker";
    vr_config config;
    vr_error error = {0};
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "%s configuration: %s\n", role, error.message);
        return 2;
    }
    const char *backend = getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    const char *skip_mode = getenv("VIDEOROLL_V2_C_DUBBING_SKIP_ONLY");
    const bool dubbing_skip = dubbing && skip_mode && !strcmp(skip_mode, "true") &&
                              (!backend || !strcmp(backend, "youdub"));
    /* The skip-only role validates a committed P1 and writes DB receipts;
     * this does not authorize remote inference, downloads or subtitles. */
    if ((!render && !dubbing_skip && config.remote_renderer_enabled) || config.worker_gateway ||
        (backend && strcmp(backend, "index-echo") == 0)) {
        (void)fprintf(stderr, "%s requires %s without a Worker gateway or Index-Echo\n", role,
                      render ? "native scheduling" : "local execution");
        return 2;
    }

    if (dubbing && !dubbing_skip && !vr_dubbing_runtime_ready(&config)) {
        (void)fprintf(stderr, "dubbing-worker requires an isolated local YouDub runtime\n");
        return 2;
    }
    struct sigaction action = {.sa_handler = request_stop, .sa_flags = SA_RESTART};
    sigset_t stop_signals;
    if (sigemptyset(&action.sa_mask) || sigemptyset(&stop_signals) ||
        sigaddset(&stop_signals, SIGTERM) || sigaddset(&stop_signals, SIGINT) ||
        sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL) ||
        sigprocmask(SIG_UNBLOCK, &stop_signals, NULL)) {
        perror("media worker signal setup");
        return 1;
    }

    vr_db_pool *database = NULL;
    const bool observe = dubbing && !dubbing_skip;
    vr_subtitle_cursor subtitle = {0};
    int status = 0;
    if (worker == VR_MEDIA_SUBTITLE) vr_asr_runtime_start(config.storage_root);
    vr_asr_runtime_watch(&stopping);
    while (!stopping) {
        bool processed = false, settled = false;
        unsigned long exhausted = 0;
        size_t recovered = 0;
        unsigned int delay = config.worker_poll_seconds;
        if (vr_asr_runtime_poll() && delay>1) delay=1;
        /* One slot per process. The claim transaction enforces shared capacity.
         * After an ambiguous commit, only a fresh DB claim may resume work. */
        bool connecting = !database;
        bool okay = database || vr_db_pool_open(config.database_url, 1U, 10U, &database, &error);
        if (observe && connecting && okay) vr_dubbing_observe(database,"running",NULL,0);
        if (okay && !stopping && !dubbing_skip) {
            okay = (worker == VR_MEDIA_SUBTITLE ? vr_worker_reconcile_exhausted_subtitles :
                    dubbing ? vr_worker_reconcile_exhausted_youdub :
                    render ? vr_worker_reconcile_exhausted_renders : vr_worker_reconcile_exhausted_downloads)
                (database, &exhausted, &error);
            /* Maintenance has released its transaction. A canceled statement
             * or a task-local error must not block admission on a usable pool. */
            if (!okay && vr_db_pool_snapshot(database).available != 0U) {
                const char *reason = error.code == VR_ERROR_LOCK_BUSY ? "lock busy" :
                    error.code == VR_ERROR_QUERY_CANCELED ? "query canceled" : "maintenance error";
                (void)fprintf(stderr, "%s exhausted cleanup deferred (%s, code %d)\n",
                              role, reason, (int)error.code);
                vr_error_clear(&error);
                okay = true;
            }
        }
        if (okay && !stopping) {
            if (worker == VR_MEDIA_SUBTITLE) {
                okay = vr_subtitle_resident_tick(database, &config, &subtitle, &processed, &error);
            } else if (dubbing) {
                okay = dubbing_skip ? vr_dubbing_skip_tick(database, NULL, NULL, &processed, &error) :
                                      vr_dubbing_resident_tick(database, &config, &processed, &error);
            } else if (!render) {
                okay = vr_download_resident_tick(database, &config, &processed, &settled, &error);
            } else if (config.remote_renderer_enabled) {
                okay = vr_render_recovery_tick(database, config.storage_root, &recovered, &error);
                if (okay && !stopping)
                    okay = vr_render_dispatch_tick(database, &config, NULL, NULL, &processed, &error);
            } else {
                okay = vr_render_local_tick(database, &config, NULL, NULL, &settled, &error);
            }
        }
        if (observe && database && !stopping)
            vr_dubbing_observe(database,okay?"idle":"fault",NULL,okay?0:(int)error.code);
        if (!okay) {
            (void)fprintf(stderr, "%s iteration failed (code %d), reconnecting in 5s\n",
                          role, (int)error.code);
            if (database) vr_db_pool_close(database);
            database = NULL;
            delay = 5U;
        } else if (processed || settled || exhausted || recovered) {
            (void)fprintf(stderr, "%s processed=%d settled=%d exhausted=%lu recovered=%zu\n",
                          role, (int)processed, (int)settled, exhausted, recovered);
            continue;
        }
        if (!stopping && !wait_for_work(delay, &stop_signals)) {
            perror("media worker wait");
            status = 1;
            break;
        }
    }
    vr_asr_runtime_close();
    if (observe && database) vr_dubbing_observe(database,"not_started",NULL,0);
    if (database) vr_db_pool_close(database);
    return status;
}
