#define _GNU_SOURCE

#include "abandoned_upload_gc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { TICK_SECONDS = 300, SWEEP_SECONDS = 3600, MIN_AGE = 86400, LIMIT = 500 };
static volatile sig_atomic_t stopping;

static void stop_gc(int sig) {
    (void)sig;
    stopping = 1;
}

static bool earlier(struct timespec a, struct timespec b) {
    return a.tv_sec < b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec < b.tv_nsec);
}

/* Rust uuid::Uuid::parse_str accepts simple, hyphenated, braced and URN. */
static bool uuid_name(const char *s, size_t length) {
    if (length == 38 && s[0] == '{' && s[37] == '}') {
        ++s;
        length -= 2;
    } else if (length == 45 && strncasecmp(s, "urn:uuid:", 9) == 0) {
        s += 9;
        length -= 9;
    }
    if (length != 32 && length != 36) return false;
    for (size_t i = 0; i < length; ++i) {
        bool dash = length == 36 && (i == 8 || i == 13 || i == 18 || i == 23);
        if (dash ? s[i] != '-' : !strchr("0123456789abcdefABCDEF", s[i])) return false;
    }
    return true;
}

static bool partial_name(const char *s) {
    static const char suffix[] = ".vr2-upload.partial";
    size_t n = strlen(s);
    if (n < sizeof(suffix)) return false;
    n -= sizeof(suffix) - 1;
    return strcmp(s + n, suffix) == 0 && uuid_name(s, n);
}

static bool absolute_root(const char *root) {
    if (!root || root[0] != '/') return false;
    for (const char *p = root + 1;;) {
        size_t n = strcspn(p, "/");
        if (!n || (n == 1 && p[0] == '.') || (n == 2 && !strncmp(p, "..", 2))) return false;
        if (!p[n]) return true;
        p += n + 1;
    }
}

/* Pin the configured root without following even ancestor links. Refuse
 * nested mounts (including bind mounts); never fall back to path traversal. */
static int open_path(int parent, const char *name, int flags) {
    struct open_how how = {
        .flags = (unsigned int)(flags | O_CLOEXEC | O_NOFOLLOW),
        .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS
    };
    if (parent != AT_FDCWD) how.resolve |= RESOLVE_BENEATH | RESOLVE_NO_XDEV;
    return (int)syscall(SYS_openat2, parent, name, &how, sizeof(how));
}

static bool owned(const struct stat *st) {
    return st->st_uid == geteuid() && !(st->st_mode & (S_IWGRP | S_IWOTH));
}

static bool same_inode(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool eligible(const struct stat *st, struct timespec cutoff) {
    return S_ISREG(st->st_mode) && owned(st) && st->st_nlink == 1 && earlier(st->st_mtim, cutoff);
}

struct directory {
    int parent;
    const char *name;
    int fd;
    struct stat id;
};

static int open_directory(struct directory *dir, int parent, const char *name) {
    dir->parent = parent;
    dir->name = name;
    dir->fd = open_path(parent, name, O_RDONLY | O_DIRECTORY);
    if (dir->fd < 0) return errno;
    if (fstat(dir->fd, &dir->id) != 0) return errno;
    return owned(&dir->id) ? 0 : EPERM;
}

struct sweep {
    struct directory root, v2, artifacts;
    struct timespec cutoff;
    unsigned int removed;
    int error;
};

static void defer(struct sweep *s, int error) {
    if (!s->error && error != ENOENT) s->error = error;
}

static bool still_named(struct sweep *s, const struct directory *dir) {
    struct stat st;
    int fd = open_path(dir->parent, dir->name, O_PATH | O_DIRECTORY);
    if (fd < 0) { defer(s, errno); return false; }
    bool okay = fstat(fd, &st) == 0;
    if (!okay) defer(s, errno);
    (void)close(fd);
    return okay && owned(&st) && same_inode(&dir->id, &st);
}

static bool inspect_partial(struct sweep *s, int parent, const char *name, struct stat *st) {
    if (fstatat(parent, name, st, AT_SYMLINK_NOFOLLOW) == 0) return eligible(st, s->cutoff);
    defer(s, errno);
    return false;
}

static void collect_partial(struct sweep *s, const struct directory *task, const char *name) {
    struct stat before, actual, current;
    if (!inspect_partial(s, task->fd, name, &before)) return;
    int fd = open_path(task->fd, name, O_RDWR | O_NONBLOCK);
    if (fd < 0) { defer(s, errno); return; }
    /* Both Rust and C writers use BSD flock, not POSIX record locks. */
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN) defer(s, errno);
    } else if (fstat(fd, &actual) != 0) {
        defer(s, errno);
    } else if (same_inode(&before, &actual) && eligible(&actual, s->cutoff) &&
               still_named(s, &s->root) && still_named(s, &s->v2) &&
               still_named(s, &s->artifacts) && still_named(s, task) &&
               inspect_partial(s, task->fd, name, &current) &&
               same_inode(&actual, &current) && !stopping) {
        /* Requires a trusted namespace: unlinkat is not an inode CAS. */
        if (unlinkat(task->fd, name, 0) == 0) ++s->removed;
        else defer(s, errno);
    }
    (void)close(fd);
}

static struct dirent *next_entry(struct sweep *s, DIR *stream) {
    if (stopping || s->removed == LIMIT) return NULL;
    errno = 0;
    struct dirent *entry = readdir(stream);
    if (!entry && errno) defer(s, errno);
    return entry;
}

static void collect_task(struct sweep *s, const char *name) {
    struct directory task;
    int error = open_directory(&task, s->artifacts.fd, name);
    if (error) {
        if (error != ENOTDIR && error != ELOOP && error != EXDEV && error != EPERM) defer(s, error);
        if (task.fd >= 0) (void)close(task.fd);
        return;
    }
    DIR *stream = fdopendir(task.fd);
    if (!stream) {
        defer(s, errno);
        (void)close(task.fd);
        return;
    }
    for (struct dirent *entry; (entry = next_entry(s, stream)) != NULL;) {
        if (partial_name(entry->d_name)) collect_partial(s, &task, entry->d_name);
    }
    (void)closedir(stream);
}

static int collect(const char *root, unsigned int *removed) {
    struct sweep s = {.root.fd = -1, .v2.fd = -1, .artifacts.fd = -1};
    DIR *stream = NULL;
    s.error = open_directory(&s.root, AT_FDCWD, root);
    if (s.error) goto done;
    int error = open_directory(&s.v2, s.root.fd, "v2");
    if (!error) error = open_directory(&s.artifacts, s.v2.fd, "artifacts");
    if (error) {
        defer(&s, error); /* Missing upload namespace is an empty sweep. */
        goto done;
    }
    stream = fdopendir(s.artifacts.fd);
    if (!stream || clock_gettime(CLOCK_REALTIME, &s.cutoff) != 0) {
        s.error = errno;
        goto done;
    }
    if (s.cutoff.tv_sec < INT64_MIN + MIN_AGE) {
        s.error = EOVERFLOW;
        goto done;
    }
    s.cutoff.tv_sec -= MIN_AGE;
    for (struct dirent *entry; (entry = next_entry(&s, stream)) != NULL;) {
        if (uuid_name(entry->d_name, strlen(entry->d_name))) collect_task(&s, entry->d_name);
    }
done:
    if (stream) (void)closedir(stream);
    else if (s.artifacts.fd >= 0) (void)close(s.artifacts.fd);
    if (s.v2.fd >= 0) (void)close(s.v2.fd);
    if (s.root.fd >= 0) (void)close(s.root.fd);
    *removed = s.removed;
    return s.error;
}

static int sweep_tick(const char *root, bool once) {
    unsigned int removed;
    int error = collect(root, &removed);
    if (once || removed) {
        (void)printf("abandoned_uploads_removed=%u\n", removed);
        (void)fflush(stdout);
    }
    if (error && !stopping) (void)fprintf(stderr, "abandoned upload cleanup deferred: %s\n", strerror(error));
    return error ? 1 : 0;
}

static bool wait_tick(struct timespec deadline, const sigset_t *signals) {
    /* Atomically unblock stop signals during pselect; no lost idle wakeup. */
    sigset_t previous;
    if (sigprocmask(SIG_BLOCK, signals, &previous) != 0) return false;
    bool okay = true;
    while (!stopping) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            okay = false;
            break;
        }
        if (!earlier(now, deadline)) break;
        struct timespec delay = {deadline.tv_sec - now.tv_sec, deadline.tv_nsec - now.tv_nsec};
        if (delay.tv_nsec < 0) {
            --delay.tv_sec;
            delay.tv_nsec += 1000000000L;
        }
        if (pselect(0, NULL, NULL, NULL, &delay, &previous) < 0 && errno != EINTR) {
            okay = false;
            break;
        }
    }
    return sigprocmask(SIG_SETMASK, &previous, NULL) == 0 && okay;
}

int vr_abandoned_upload_gc_main(bool once) {
    const char *root = getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if (!absolute_root(root)) {
        (void)fprintf(stderr, "abandoned upload cleanup requires an absolute VIDEOROLL_V2_STORAGE_ROOT with no dot or empty components\n");
        return 2;
    }
    struct sigaction action = {.sa_handler = stop_gc};
    sigset_t signals;
    if (sigemptyset(&action.sa_mask) != 0 || sigemptyset(&signals) != 0 ||
        sigaddset(&signals, SIGTERM) != 0 || sigaddset(&signals, SIGINT) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0 || sigaction(SIGINT, &action, NULL) != 0 ||
        sigprocmask(SIG_UNBLOCK, &signals, NULL) != 0) {
        perror("abandoned upload cleanup signals");
        return 1;
    }
    if (once) return sweep_tick(root, true);

    struct timespec slot, due;
    if (clock_gettime(CLOCK_MONOTONIC, &slot) != 0) goto clock_failed;
    due = slot;
    while (!stopping) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) goto clock_failed;
        if (!earlier(now, due)) {
            /* Rust checks the hourly deadline on its immediate and 300s
             * interval ticks. Reset before the attempt, even on failure. */
            due = now;
            due.tv_sec += SWEEP_SECONDS;
            if (!stopping) (void)sweep_tick(root, false);
        }
        slot.tv_sec += TICK_SECONDS;
        if (!wait_tick(slot, &signals)) goto clock_failed;
    }
    return 0;
clock_failed:
    perror("abandoned upload cleanup clock/wait");
    return 1;
}
