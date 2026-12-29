#define _POSIX_C_SOURCE 200809L

#include "youtube_home_worker.h"

#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/youtube_home_scan.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>

enum { HOME_TICK_SECONDS = 60 };

/* Return 0 on a tick, 1 on stop and -1 on a wait failure. Compute the next
 * deadline from the original cadence, without replaying missed ticks. */
static int wait_for_tick(const sigset_t *signals, struct timespec *deadline) {
    for (;;) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
        const bool tick = now.tv_sec > deadline->tv_sec ||
            (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
        struct timespec delay = {0};
        if (!tick) {
            delay.tv_sec = deadline->tv_sec - now.tv_sec;
            delay.tv_nsec = deadline->tv_nsec - now.tv_nsec;
            if (delay.tv_nsec < 0) {
                --delay.tv_sec;
                delay.tv_nsec += 1000000000L;
            }
        }
        if (sigtimedwait(signals, NULL, &delay) >= 0) return 1;
        if (errno == EINTR) continue;
        if (errno != EAGAIN) return -1;
        if (tick) {
            time_t elapsed = now.tv_sec - deadline->tv_sec;
            if (now.tv_nsec < deadline->tv_nsec) --elapsed;
            deadline->tv_sec += (elapsed / HOME_TICK_SECONDS + 1) * HOME_TICK_SECONDS;
            return 0;
        }
    }
}

int vr_youtube_home_worker_main(bool once) {
    vr_config config;
    vr_error error = {0};
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "youtube-home-worker: invalid configuration (%d)\n", error.code);
        return 2;
    }

    sigset_t signals;
    struct timespec deadline;
    if (!once && (sigemptyset(&signals) != 0 || sigaddset(&signals, SIGTERM) != 0 ||
                  sigaddset(&signals, SIGINT) != 0 ||
                  sigprocmask(SIG_BLOCK, &signals, NULL) != 0 ||
                  clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)) {
        perror("youtube-home-worker setup");
        return 1;
    }

    vr_db_pool *db = NULL;
    int status = 0;
    for (;;) {
        if (!once) {
            const int ready = wait_for_tick(&signals, &deadline);
            if (ready != 0) {
                if (ready < 0) {
                    perror("youtube-home-worker wait");
                    status = 1;
                }
                break;
            }
        }
        bool ran = false;
        vr_error_clear(&error);
        if ((db == NULL && !vr_db_pool_open(config.database_url, 2U, 5U, &db, &error)) ||
            !vr_youtube_home_scan_run_due(db, &config, &ran, &error)) {
            (void)fprintf(stderr, "youtube-home-worker: tick failed (%d)\n", error.code);
            if (db != NULL) vr_db_pool_close(db);
            db = NULL;
            if (once) {
                status = 1;
                break;
            }
        } else if (once) {
            (void)printf("home_scan_run=%s\n", ran ? "true" : "false");
            break;
        } else if (ran) {
            (void)fprintf(stderr, "youtube-home-worker: scheduled scan completed\n");
        }
    }
    if (db != NULL) vr_db_pool_close(db);
    return status;
}
