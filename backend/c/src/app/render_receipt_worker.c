#define _POSIX_C_SOURCE 200809L

#include "render_receipt_worker.h"
#include "videoroll/config.h"
#include "videoroll/render_recovery.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

enum { PERIOD_SECONDS = 5, TICK_LIMIT_SECONDS = 300, STOP_GRACE_SECONDS = 3 };
static volatile sig_atomic_t stop_requested;

static void stop_tick(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

static bool stopping(void) { return stop_requested != 0; }

static bool set_query_bounds(vr_db_pool *db, vr_error *error) {
    static const char sql[] =
        "SELECT set_config('statement_timeout','30s',false),"
        " set_config('idle_in_transaction_session_timeout','30s',false)";
    vr_db_result *first = NULL, *second = NULL;
    /* Retain the first result to force setup on the other pool connection.
     * A PostgreSQL query already sent may continue after client death. */
    bool okay = vr_db_query_params(db, sql, 0, NULL, &first, error) &&
        !stopping() && vr_db_query_params(db, sql, 0, NULL, &second, error);
    vr_db_result_free(second);
    vr_db_result_free(first);
    return okay;
}

static int run_tick(const vr_config *config, const sigset_t *stop_signals, pid_t parent) {
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) == -1 || getppid() != parent) return 1;
#else
    (void)parent;
#endif
    struct sigaction action = {.sa_handler = stop_tick, .sa_mask = *stop_signals};
    if (sigaction(SIGTERM, &action, NULL) != 0 || sigaction(SIGINT, &action, NULL) != 0 ||
        sigprocmask(SIG_UNBLOCK, stop_signals, NULL) != 0) return 1;
    if (stopping()) return 0;

    vr_db_pool *db = NULL;
    vr_error error;
    size_t settled = 0U;
    if (!vr_db_pool_open(config->database_url, 2U, 10U, &db, &error)) {
        if (!stopping()) (void)fprintf(stderr, "render-receipt-worker: database unavailable\n");
        return stopping() ? 0 : 1;
    }
    bool okay = stopping() || (set_query_bounds(db, &error) &&
        vr_render_recovery_tick_interruptible(db, config->storage_root, &settled, stopping, &error));
    if (stopping()) okay = true;
    vr_db_pool_close(db);
    if (!okay) (void)fprintf(stderr, "render-receipt-worker: tick deferred: %s\n", error.message);
    if (settled) (void)fprintf(stderr, "render-receipt-worker: settled render receipts: %zu\n", settled);
    return okay ? 0 : 1;
}

/* 0 = deadline, -1 = error, otherwise a synchronously consumed signal. */
static int wait_until(const sigset_t *signals, struct timespec deadline, struct timespec now) {
    struct timespec delay = {deadline.tv_sec - now.tv_sec, deadline.tv_nsec - now.tv_nsec};
    if (delay.tv_nsec < 0) {
        --delay.tv_sec;
        delay.tv_nsec += 1000000000L;
    }
    if (delay.tv_sec < 0) delay = (struct timespec){0};
    int signal_number;
    do { signal_number = sigtimedwait(signals, NULL, &delay); }
    while (signal_number == -1 && errno == EINTR);
    return signal_number == -1 && errno == EAGAIN ? 0 : signal_number;
}

static bool stop_signal(int signal_number) {
    return signal_number == SIGTERM || signal_number == SIGINT;
}

/* libpq and filesystem reads are synchronous. Let the current unit finish
 * first, but never let an unresponsive tick keep the parent alive indefinitely. */
static bool supervise(pid_t child, const sigset_t *signals, struct timespec deadline,
                      bool *shutdown) {
    bool interrupt_sent = false;
    bool kill_sent = false;
    for (;;) {
        int status;
        pid_t reaped = waitpid(child, &status, WNOHANG);
        if (reaped == child) {
            if (!*shutdown && !interrupt_sent && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
                (void)fprintf(stderr, "render-receipt-worker: tick did not finish successfully\n");
            return true;
        }
        if (reaped < 0 && errno != EINTR) break;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) break;
        int signal_number = wait_until(signals, deadline, now);
        if (signal_number < 0) break;
        if (stop_signal(signal_number)) *shutdown = true;
        if (!interrupt_sent && (*shutdown || signal_number == 0)) {
            if (!*shutdown) (void)fprintf(stderr, "render-receipt-worker: tick deadline reached\n");
            if (kill(child, SIGTERM) == -1 && errno != ESRCH) break;
            interrupt_sent = true;
            if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) break;
            deadline.tv_sec += STOP_GRACE_SECONDS;
        } else if (signal_number == 0) {
            if (kill_sent) break;
            (void)fprintf(stderr, "render-receipt-worker: stopping blocked tick; check durable receipts\n");
            if (kill(child, SIGKILL) == -1 && errno != ESRCH) break;
            kill_sent = true;
            if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) break;
            ++deadline.tv_sec;
        }
    }
    (void)kill(child, SIGKILL);
    return false;
}

int vr_run_render_receipt_worker(void) {
    sigset_t stop_signals, signals;
    if (sigemptyset(&stop_signals) != 0 || sigaddset(&stop_signals, SIGTERM) != 0 ||
        sigaddset(&stop_signals, SIGINT) != 0) return 1;
    signals = stop_signals;
    struct sigaction action = {.sa_handler = SIG_DFL, .sa_mask = stop_signals};
    if (sigaddset(&signals, SIGCHLD) != 0 || sigprocmask(SIG_BLOCK, &signals, NULL) != 0 ||
        sigaction(SIGCHLD, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0) return 1;

    vr_config config;
    vr_error error;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "configuration error: %s\n", error.message);
        return 2;
    }
    struct timespec next;
    if (clock_gettime(CLOCK_MONOTONIC, &next) != 0) return 1;
    pid_t parent = getpid();
    bool shutdown = false;
    while (!shutdown) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 1;
        int signal_number = wait_until(&signals, next, now);
        if (signal_number < 0) return 1;
        if (stop_signal(signal_number)) break;
        if (signal_number != 0) continue;

        /* Match Tokio Skip: one immediate overdue tick, then the next grid
         * time. Advance when dispatching, not when work finishes. */
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 1;
        time_t elapsed = now.tv_sec - next.tv_sec - (now.tv_nsec < next.tv_nsec ? 1 : 0);
        next.tv_sec += (elapsed / PERIOD_SECONDS + 1) * PERIOD_SECONDS;
        struct timespec deadline = now;
        deadline.tv_sec += TICK_LIMIT_SECONDS;
        pid_t child = fork();
        if (child == 0) _exit(run_tick(&config, &stop_signals, parent));
        if (child < 0 || !supervise(child, &signals, deadline, &shutdown)) {
            (void)fprintf(stderr, "render-receipt-worker: could not supervise tick\n");
            return 1;
        }
    }
    return 0;
}
