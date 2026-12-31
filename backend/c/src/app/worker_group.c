#define _GNU_SOURCE

#include "worker_group.h"

#include <stdio.h>
#ifdef __linux__
#include "videoroll/publish_cleanup_gate.h"
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Only leaf, database-only residents. Each owns its existing timer, cursor,
 * connection policy and config checks. Never infer roles from feature flags. */
typedef struct {
    const char *name;
    const char *required_flag;
    bool exclusive;
} role;

static const role allowed[] = {
    {"worker-maintenance", NULL, false},
    /* Recovery must not race other starts; there is no readiness barrier. */
    {"worker-maintenance-with-reboot-recovery", NULL, true},
    {"auth-login-limit-gc", NULL, false},
    {"storage-retention-worker", NULL, false},
    {"publish-timeout-worker", NULL, false},
    {"publish-cleanup-worker", NULL, false},
    {"publish-batch-finished-worker", "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", false},
    {"social-reconcile-worker", "VIDEOROLL_V2_ENABLE_SAU_PUBLISH", false},
    {"bili-p2-reconcile-worker", "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI", false}
};

enum { ROLE_COUNT = sizeof(allowed) / sizeof(allowed[0]), STOP_SECONDS = 5, KILL_SECONDS = 1 };

typedef struct {
    const role *selected;
    pid_t pid;
} worker;

static bool enabled(const char *flag) {
    const char *value = getenv(flag);
    return value && !strcmp(value, "true");
}

static bool select_roles(int count, char **roles, worker *group) {
    if (!roles || count < 1 || count > ROLE_COUNT) return false;
    for (int i = 0; i < count; ++i) {
        if (!roles[i]) return false;
        const role *selected = NULL;
        for (int j = 0; j < ROLE_COUNT; ++j) {
            if (!strcmp(roles[i], allowed[j].name)) selected = &allowed[j];
        }
        if (!selected || (selected->exclusive && count != 1)) return false;
        const char *missing = !strcmp(selected->name, "publish-cleanup-worker")
            ? vr_publish_cleanup_missing_flag()
            : (selected->required_flag && !enabled(selected->required_flag) ? selected->required_flag : NULL);
        if (missing) {
            fprintf(stderr, "worker-group: %s requires %s=true\n", selected->name, missing);
            return false;
        }
        for (int j = 0; j < i; ++j) {
            if (group[j].selected == selected) return false;
        }
        group[i].selected = selected;
    }
    return true;
}

/* Block before fork. In particular, inherited SIG_IGN / SA_NOCLDWAIT must
 * not cause automatic reaping (or make a stored PID reusable behind us). */
static bool prepare_signals(sigset_t *signals) {
    static const int watched[] = {SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGCHLD};
    struct sigaction action = {.sa_handler = SIG_DFL};
    if (sigemptyset(signals) || sigemptyset(&action.sa_mask)) return false;
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i) {
        if (sigaddset(signals, watched[i])) return false;
    }
    if (sigprocmask(SIG_BLOCK, signals, NULL)) return false;
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i) {
        if (sigaction(watched[i], &action, NULL)) return false;
    }
    return true;
}

static void launch(const role *selected, pid_t supervisor, const sigset_t *signals) {
    /* Check after arming: the parent may have died even before this fork
     * returned in the child. No PATH lookup, argv[0] reuse or shell. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) || getppid() != supervisor ||
        close_range(3U, ~0U, 0) || sigprocmask(SIG_UNBLOCK, signals, NULL)) _exit(126);
    execl("/proc/self/exe", "videoroll-c", selected->name, (char *)NULL);
    _exit(127);
}

/* One SIGCHLD may represent several exits. Never reap unrelated children. */
static int reap(worker *group, int count, bool stopping, const char **failure) {
    int live = 0;
    for (int i = 0; i < count; ++i) {
        if (!group[i].pid) continue;
        int status;
        pid_t result;
        do { result = waitpid(group[i].pid, &status, WNOHANG); } while (result < 0 && errno == EINTR);
        if (result == 0) {
            ++live;
            continue;
        }
        if (!stopping || result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (!*failure) *failure = group[i].selected->name;
        }
        group[i].pid = 0;
    }
    return live;
}

/* Use a single monotonic budget across all roles, even during signal storms. */
static bool stop_all(worker *group, int count, int signo, int seconds,
                     const sigset_t *signals, const char **failure) {
    for (int i = 0; i < count; ++i) {
        if (group[i].pid && kill(group[i].pid, signo) && errno != ESRCH && !*failure)
            *failure = group[i].selected->name;
    }
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) return false;
    deadline.tv_sec += seconds;
    while (reap(group, count, true, failure)) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return false;
        struct timespec delay = {deadline.tv_sec - now.tv_sec, deadline.tv_nsec - now.tv_nsec};
        if (delay.tv_nsec < 0) {
            --delay.tv_sec;
            delay.tv_nsec += 1000000000L;
        }
        if (delay.tv_sec < 0 || (!delay.tv_sec && !delay.tv_nsec)) return false;
        if (sigtimedwait(signals, NULL, &delay) < 0 && errno != EINTR && errno != EAGAIN) return false;
    }
    return true;
}

static int supervise(worker *group, int count, const char *name) {
    sigset_t signals;
    if (!prepare_signals(&signals)) {
        fprintf(stderr, "%s: signal setup failed\n", name);
        return 1;
    }
    const pid_t supervisor = getpid();
    const char *failure = NULL;
    int started = 0;
    for (;;) {
        /* Consume pending shutdown or child death before each further start. */
        const struct timespec poll = {0};
        int signo = sigtimedwait(&signals, NULL, started < count ? &poll : NULL);
        if (signo == SIGCHLD) {
            (void)reap(group, started, false, &failure);
            if (failure) break;
        } else if (signo > 0) {
            break;
        } else if (errno == EAGAIN && started < count) {
            pid_t pid = fork();
            if (pid == 0) launch(group[started].selected, supervisor, &signals);
            if (pid < 0) {
                failure = group[started].selected->name;
                break;
            }
            group[started++].pid = pid;
        } else if (errno != EINTR) {
            failure = "signal wait";
            break;
        }
    }
    /* Do not block on diagnostics while other residents may still be live. */
    if (!stop_all(group, started, SIGTERM, STOP_SECONDS, &signals, &failure)) {
        bool reaped = stop_all(group, started, SIGKILL, KILL_SECONDS, &signals, &failure);
        fprintf(stderr, "%s: forced shutdown%s; reconcile before restart\n", name,
                reaped ? "" : ", reaping incomplete");
        return 1;
    }
    if (failure) fprintf(stderr, "%s: %s failed or exited; reconcile before restart\n", name, failure);
    return failure ? 1 : 0;
}

int vr_worker_group_main(int count, char **roles) {
    worker group[ROLE_COUNT] = {0};
    if (!enabled("VIDEOROLL_C_ENABLE_WORKER_GROUP")) {
        fprintf(stderr, "worker-group requires VIDEOROLL_C_ENABLE_WORKER_GROUP=true\n");
        return 2;
    }
    if (!select_roles(count, roles, group)) {
        fprintf(stderr, "worker-group: expected explicit, enabled, non-overlapping resident roles\n");
        return 2;
    }
    return supervise(group, count, "worker-group");
}

/* A separate, fixed homogeneous pool. Never admit media roles, duplicates
 * or user-provided process names through the worker-group allow-list. */
int vr_download_local_pool_main(unsigned int count) {
    static const role local = {"download-ordinary-local-worker", "VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_WORKER", false};
    worker group[32] = {0};
    if (!enabled("VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_POOL") || !enabled(local.required_flag) ||
        count < 1 || count > sizeof(group) / sizeof(group[0])) {
        fprintf(stderr, "local pool requires VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_POOL=true, "
                        "VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_WORKER=true and 1..32 workers\n");
        return 2;
    }
    for (unsigned int i = 0; i < count; ++i) group[i].selected = &local;
    return supervise(group, (int)count, "download-ordinary-local-pool");
}
#else
int vr_download_local_pool_main(unsigned int count) {
    (void)count;
    fprintf(stderr, "local pool requires Linux parent-death supervision\n");
    return 2;
}
int vr_worker_group_main(int count, char **roles) {
    (void)count;
    (void)roles;
    fprintf(stderr, "worker-group requires Linux parent-death supervision\n");
    return 2;
}
#endif
