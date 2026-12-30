#define _GNU_SOURCE

#include "worker_group.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

/* Test-only link seam. There is no fixture flag or executable override in
 * the production supervisor. Each parent-side line identifies a real fork. */
pid_t __real_fork(void);
pid_t __wrap_fork(void) {
    static int calls;
    if (getenv("FAIL_SECOND") && ++calls == 2) {
        errno = EAGAIN;
        return -1;
    }
    pid_t pid = __real_fork();
    if (pid > 0) dprintf(STDOUT_FILENO, "fork %ld\n", (long)pid);
    return pid;
}

static int resident(const char *name) {
    int death = 0;
    sigset_t mask;
    if (prctl(PR_GET_PDEATHSIG, &death) || death != SIGKILL ||
        sigprocmask(SIG_SETMASK, NULL, &mask) || fcntl(42, F_GETFD) != -1 || errno != EBADF) return 90;
    const int watched[] = {SIGINT, SIGTERM, SIGCHLD, SIGQUIT, SIGHUP};
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i) {
        struct sigaction action;
        if (sigaction(watched[i], NULL, &action) || action.sa_handler != SIG_DFL ||
            sigismember(&mask, watched[i])) return 91;
    }
    sigset_t events;
    sigemptyset(&events);
    sigaddset(&events, SIGTERM);
    sigaddset(&events, SIGUSR1);
    sigaddset(&events, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &events, NULL)) return 92;
    dprintf(STDOUT_FILENO, "start %ld %s\n", (long)getpid(), name);
    for (;;) {
        int signo;
        if (sigwait(&events, &signo)) return 93;
        if (signo == SIGUSR1) return 0;
        if (signo == SIGUSR2) return 7;
        dprintf(STDOUT_FILENO, "term %ld\n", (long)getpid());
        if (!getenv("STUB_STUCK")) return 0;
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "worker-group")) {
        /* Simulate a hostile inherited mask, ignored signals and leaked fd. */
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGCHLD);
        if (sigprocmask(SIG_BLOCK, &mask, NULL) || signal(SIGCHLD, SIG_IGN) == SIG_ERR ||
            dup2(STDOUT_FILENO, 42) != 42) return 94;
        if (getenv("PENDING_STOP")) {
            sigset_t pending;
            if (signal(SIGTERM, SIG_DFL) == SIG_ERR || raise(SIGTERM) || sigpending(&pending) ||
                sigismember(&pending, SIGTERM) != 1) return 96;
        } else if (signal(SIGTERM, SIG_IGN) == SIG_ERR) return 97;
        return vr_worker_group_main(argc - 2, argv + 2);
    }
    if (argc != 2 || strcmp(argv[0], "videoroll-c")) return 95;
    return resident(argv[1]);
}
