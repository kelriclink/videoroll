/* Caller holds the control, resident-start and native pipeline locks. */
#include <poll.h>
#include <stddef.h>
#include <linux/magic.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>

#define YD_PIPELINE_LOCK ".native-pipeline.lock"
#define YD_SHUTDOWN_PID "voxcpm-resident.pid"
#define YD_SHUTDOWN_LAUNCH "voxcpm-resident.launch.json"
#define YD_SHUTDOWN_SOCKET "voxcpm-resident.sock"

typedef struct {
    const char *name;
    struct stat stamp;
    bool exists;
} yd_shutdown_file;

static bool shutdown_snapshot(int dir, yd_shutdown_file *file, bool socket_file) {
    file->exists = false;
    if (fstatat(dir, file->name, &file->stamp, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT;
    file->exists = true;
    return file->stamp.st_uid == geteuid() && file->stamp.st_nlink == 1 &&
        !(file->stamp.st_mode & 0022U) &&
        (socket_file ? S_ISSOCK(file->stamp.st_mode) : S_ISREG(file->stamp.st_mode));
}

static bool shutdown_same(int dir, const yd_shutdown_file *file, bool allow_missing) {
    struct stat current;
    if (fstatat(dir, file->name, &current, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT && (!file->exists || allow_missing);
    return file->exists && yd_same_stamp(&current, &file->stamp);
}

static bool shutdown_read(int dir, const char *name, const struct stat *stamp,
        char *data, size_t capacity, size_t *length) {
    int pin = openat(dir, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (pin < 0) return false;
    int fd = -1;
    struct stat pinned, current;
    bool ok = false;
    size_t used = 0;
    if (fstat(pin, &pinned) || !S_ISREG(pinned.st_mode) ||
            (stamp && !yd_same_stamp(&pinned, stamp))) goto done;
    char source[64];
    (void)snprintf(source, sizeof(source), "/proc/self/fd/%d", pin);
    fd = open(source, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &current) || current.st_dev != pinned.st_dev || current.st_ino != pinned.st_ino) goto done;
    while (used < capacity) {
        ssize_t got = read(fd, data + used, capacity - used);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) goto done;
        if (got == 0) { ok = true; break; }
        used += (size_t)got;
    }
    if (stamp && (fstat(fd, &current) || !yd_same_stamp(&current, stamp))) ok = false;
done:
    if (fd >= 0) close(fd);
    close(pin);
    *length = used;
    return ok;
}

static bool shutdown_pid(int dir, const yd_shutdown_file *pid_file,
        const yd_shutdown_file *launch_file, pid_t *pid) {
    char pid_text[64], launch[4096];
    size_t n, launch_len;
    uint64_t number = 0;
    if (pid_file->exists) {
        if (!shutdown_read(dir, pid_file->name, &pid_file->stamp, pid_text, sizeof(pid_text) - 1U, &n)) return false;
        pid_text[n] = '\0';
        size_t first = strspn(pid_text, " \t\r\n"), digits = strspn(pid_text + first, "0123456789");
        if (!digits || first + digits + strspn(pid_text + first + digits, " \t\r\n") != n) return false;
        errno = 0;
        number = strtoull(pid_text + first, NULL, 10);
        if (errno || number < 2U || number > INT_MAX) return false;
    }
    if (!launch_file->exists) {
        *pid = (pid_t)number;
        return number != (uint64_t)getpid();
    }
    if (!shutdown_read(dir, launch_file->name, &launch_file->stamp, launch, sizeof(launch), &launch_len)) return false;
    yyjson_doc *doc = yyjson_read(launch, launch_len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc), *key, *value;
    size_t i, count;
    unsigned pid_keys = 0, log_keys = 0;
    bool valid = yyjson_is_obj(root);
    uint64_t receipt_pid = 0;
    yyjson_obj_foreach(root, i, count, key, value) {
        if (yyjson_equals_str(key, "pid")) {
            ++pid_keys;
            valid = valid && yyjson_is_uint(value);
            receipt_pid = yyjson_get_uint(value);
        } else if (yyjson_equals_str(key, "log_start")) {
            ++log_keys;
            valid = valid && yyjson_is_uint(value);
        }
    }
    yyjson_doc_free(doc);
    if (!valid || pid_keys != 1U || log_keys != 1U || (number && number != receipt_pid) ||
            receipt_pid < 2U || receipt_pid > INT_MAX || receipt_pid == (uint64_t)getpid()) return false;
    *pid = (pid_t)receipt_pid;
    return true;
}

static bool shutdown_start_ticks(int proc, pid_t pid, uint64_t *ticks) {
    char data[4096];
    size_t n;
    if (!shutdown_read(proc, "stat", NULL, data, sizeof(data) - 1U, &n)) return false;
    data[n] = '\0';
    const char *field = strrchr(data, ')');
    if (!field || strlen(field) < 5U || field[1] != ' ' || field[3] != ' ' ||
            field[2] == 'Z' || field[2] == 'X' || field[2] == 'x') return false;
    field += 4;
    uint64_t pgrp = 0, session = 0;
    for (unsigned index = 4U; index <= 22U; ++index) {
        size_t length = strcspn(field, " \n");
        if (!length || (index < 22U && field[length] != ' ')) return false;
        if (index == 5U || index == 6U || index == 22U) {
            if (strspn(field, "0123456789") != length) return false;
            errno = 0;
            unsigned long long value = strtoull(field, NULL, 10);
            if (errno) return false;
            if (index == 5U) pgrp = value;
            else if (index == 6U) session = value;
            else *ticks = value;
        }
        field += length + (field[length] == ' ' ? 1U : 0U);
    }
    return pgrp == (uint64_t)pid && session == (uint64_t)pid && *ticks != 0;
}

/* The canonical launch script may belong to a prior immutable release. */
static bool shutdown_release(const char *bridge, char releases[PATH_MAX]) {
    static const char suffix[] = "/scripts/native/youdub_bridge.py";
    size_t n = strlen(bridge), tail = sizeof(suffix) - 1U;
    if (n <= tail || strcmp(bridge + n - tail, suffix)) return false;
    char release[PATH_MAX], revision_path[PATH_MAX];
    memcpy(release, bridge, n - tail);
    release[n - tail] = '\0';
    const char *leaf = strrchr(release, '/');
    if (!leaf || strlen(leaf + 1) != 12U || strncmp(leaf + 1, "rust-", 5U) ||
            strspn(leaf + 6, "0123456789abcdefABCDEF") != 7U ||
            !yd_path(revision_path, release, "SOURCE_REVISION")) return false;
    size_t parent_len = (size_t)(leaf - release);
    memcpy(releases, release, parent_len);
    releases[parent_len] = '\0';
    const char *parent = strrchr(releases, '/');
    if (!parent || strcmp(parent + 1, "releases")) return false;
    static const char *const entries[] = {"scripts", "scripts/native"};
    struct stat st;
    if (lstat(releases, &st) || !S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022U) ||
            lstat(release, &st) || !S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022U)) return false;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        char path[PATH_MAX];
        if (!yd_path(path, release, entries[i]) || lstat(path, &st) || !S_ISDIR(st.st_mode) ||
                st.st_uid != 0 || (st.st_mode & 0022U)) return false;
    }
    if (lstat(bridge, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022U) ||
            lstat(revision_path, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022U)) return false;
    char revision[64];
    if (!shutdown_read(AT_FDCWD, revision_path, &st, revision, sizeof(revision) - 1U, &n)) return false;
    revision[n] = '\0';
    size_t prefix = strspn(revision, " \t\r\n"), hex = strspn(revision + prefix, "0123456789abcdefABCDEF");
    return hex == 40U && !strncmp(revision + prefix, leaf + 6, 7U) &&
        prefix + hex + strspn(revision + prefix + hex, " \t\r\n") == n;
}

static bool shutdown_identity(int proc, pid_t pid, const yd_paths *paths, uint64_t *start_ticks) {
    char args[PATH_MAX * 2U + 32U], actual[PATH_MAX], expected[PATH_MAX];
    struct stat proc_info, executable, interpreter;
    struct statfs proc_fs;
    uint64_t before = 0, after = 0;
    size_t length = 0;
    if (fstat(proc, &proc_info) || proc_info.st_uid != geteuid() ||
            fstatfs(proc, &proc_fs) || proc_fs.f_type != PROC_SUPER_MAGIC ||
            !shutdown_start_ticks(proc, pid, &before) || (*start_ticks && before != *start_ticks) ||
            !paths->python || !realpath(paths->python, expected) || !trusted_entry(expected, false, true) ||
            stat(expected, &interpreter) || fstatat(proc, "exe", &executable, 0) ||
            executable.st_dev != interpreter.st_dev || executable.st_ino != interpreter.st_ino ||
            !shutdown_read(proc, "cmdline", NULL, args, sizeof(args), &length) || !length || args[length - 1U]) return false;
    size_t python_len = strlen(args) + 1U;
    if (python_len >= length) return false;
    const char *script = args + python_len;
    size_t serve = python_len + strlen(script) + 1U;
    if (serve >= length || length - serve != sizeof("--serve") || strcmp(args + serve, "--serve") ||
            script[0] != '/' || !realpath(script, actual) || !trusted_entry(actual, false, false) ||
            !paths->bridge || !realpath(paths->bridge, expected) || !trusted_entry(expected, false, false)) return false;
    if (strcmp(actual, expected)) {
        char a[PATH_MAX], b[PATH_MAX];
        if (!shutdown_release(actual, a) || !shutdown_release(expected, b) || strcmp(a, b)) return false;
    }

    const size_t capacity = 128U * 1024U;
    char *environment = malloc(capacity);
    if (!environment) return false;
    bool matching_runtime = false;
    if (shutdown_read(proc, "environ", NULL, environment, capacity, &length) && length && !environment[length - 1U]) {
        static const char key[] = "VIDEOROLL_YOUDUB_RUNTIME=";
        unsigned matches = 0;
        for (size_t at = 0; at < length; at += strlen(environment + at) + 1U) {
            if (strncmp(environment + at, key, sizeof(key) - 1U)) continue;
            const char *path = environment + at + sizeof(key) - 1U;
            ++matches;
            matching_runtime = path[0] == '/' && realpath(path, actual) && !strcmp(actual, paths->runtime);
        }
        matching_runtime = matches == 1U && matching_runtime;
    }
    vr_crypto_clear(environment, capacity);
    free(environment);
    if (!matching_runtime || !shutdown_start_ticks(proc, pid, &after) || after != before) return false;
    *start_ticks = before;
    return true;
}

typedef enum { YD_SOCKET_UNKNOWN, YD_SOCKET_OWNED, YD_SOCKET_DEAD } yd_socket_state;

static yd_socket_state shutdown_socket(int dir, const yd_shutdown_file *file, pid_t pid) {
    if (!file->exists) return shutdown_same(dir, file, false) ? YD_SOCKET_DEAD : YD_SOCKET_UNKNOWN;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return YD_SOCKET_UNKNOWN;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int length = snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/%s", dir, file->name);
    yd_socket_state state = YD_SOCKET_UNKNOWN;
    if (length <= 0 || (size_t)length >= sizeof(addr.sun_path) || !shutdown_same(dir, file, true)) goto done;
    int rc = connect(fd, (const struct sockaddr *)&addr,
        (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)length + 1U));
    if (rc != 0) {
        if ((errno == ECONNREFUSED || errno == ENOENT) && shutdown_same(dir, file, true)) state = YD_SOCKET_DEAD;
        goto done;
    }
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (pid > 0 && getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
            size == sizeof(peer) && peer.uid == geteuid() && peer.pid == pid && shutdown_same(dir, file, false))
        state = YD_SOCKET_OWNED;
done:
    close(fd);
    return state;
}

/* A pidfd stays tied to the same process even if the numeric PID is reused. */
static int shutdown_wait(int fd, int timeout_ms) {
    int64_t now = ms_now();
    if (now < 0) return -1;
    int64_t deadline = now + timeout_ms;
    for (;;) {
        struct pollfd watch = {.fd = fd, .events = POLLIN};
        int rc = poll(&watch, 1, (int)(deadline - now));
        if (rc == 0) return 0;
        if (rc > 0) return watch.revents & POLLIN ? 1 : -1;
        if (errno != EINTR || (now = ms_now()) < 0) return -1;
        if (now >= deadline) return timeout_ms ? 0 : -1;
    }
}

static bool shutdown_files_same(int dir, const yd_shutdown_file *files, bool allow_missing) {
    for (size_t i = 0; i < 3U; ++i)
        if (!shutdown_same(dir, files + i, allow_missing)) return false;
    return true;
}

static bool shutdown_scope(const yd_paths *paths, int dir, int control, int start, int pipeline) {
    return same_runtime(paths->runtime, dir) && yd_named_lock(dir, control, YD_LOCK) &&
        yd_named_lock(dir, start, YD_START_LOCK) && yd_named_lock(dir, pipeline, YD_PIPELINE_LOCK);
}

static bool shutdown_cleanup(int dir, const yd_shutdown_file *files) {
    if (!shutdown_files_same(dir, files, true) || shutdown_socket(dir, files, 0) != YD_SOCKET_DEAD) return false;
    for (size_t i = 0; i < 3U; ++i) {
        const yd_shutdown_file *file = files + i;
        if (!shutdown_same(dir, file, true) ||
            (file->exists && unlinkat(dir, file->name, 0) != 0 && errno != ENOENT)) return false;
    }
    return yd_resident_files_absent(dir) && fsync(dir) == 0;
}

static bool yd_shutdown_resident(const yd_paths *paths, int dir, int control, int start,
        int pipeline, bool stop_live, const atomic_bool *cancel) {
    yd_shutdown_file files[] = {{.name = YD_SHUTDOWN_SOCKET},
        {.name = YD_SHUTDOWN_LAUNCH}, {.name = YD_SHUTDOWN_PID}};
    pid_t pid;
    if (cancelled(cancel) || !shutdown_scope(paths, dir, control, start, pipeline) ||
            !shutdown_snapshot(dir, &files[0], true) || !shutdown_snapshot(dir, &files[1], false) ||
            !shutdown_snapshot(dir, &files[2], false)) return false;
    if (!files[0].exists && !files[1].exists && !files[2].exists) return true;
    if (!shutdown_pid(dir, &files[2], &files[1], &pid)) return false;
    if (pid == 0) return !cancelled(cancel) && shutdown_scope(paths, dir, control, start, pipeline) &&
        shutdown_cleanup(dir, files);
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0) {
        /* A stale receipt is removable only when no live peer uses its socket. */
        return errno == ESRCH && !cancelled(cancel) && shutdown_scope(paths, dir, control, start, pipeline) &&
            shutdown_cleanup(dir, files);
    }
    char proc_path[64];
    (void)snprintf(proc_path, sizeof(proc_path), "/proc/%ld", (long)pid);
    int proc = stop_live ? open(proc_path, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    uint64_t start_ticks = 0;
    int stopped = shutdown_wait(pidfd, 0);
    bool signalled = false;
    for (unsigned phase = 0; stop_live && stopped == 0 && phase < 2U; ++phase) {
        if (proc < 0 || !files[1].exists || !files[2].exists || (phase == 0 && cancelled(cancel)) ||
                !shutdown_scope(paths, dir, control, start, pipeline) ||
                !shutdown_files_same(dir, files, phase != 0) ||
                !shutdown_identity(proc, pid, paths, &start_ticks)) break;
        yd_socket_state peer = shutdown_socket(dir, &files[0], pid);
        if (peer == YD_SOCKET_UNKNOWN ||
                (peer != YD_SOCKET_OWNED && phase == 0 && files[0].exists) ||
                !shutdown_files_same(dir, files, phase != 0) ||
                !shutdown_identity(proc, pid, paths, &start_ticks) ||
                (phase == 0 && cancelled(cancel))) break;
        stopped = shutdown_wait(pidfd, 0);
        if (stopped != 0) break;
        /* Once TERM is accepted, finish the bounded shutdown if the client
         * disconnects. The locks stay held through cleanup and the write. */
        if (syscall(SYS_pidfd_send_signal, pidfd, phase == 0 ? SIGTERM : SIGKILL, NULL, 0) != 0) break;
        signalled = true;
        stopped = shutdown_wait(pidfd, 5000);
    }
    if (stopped == 0) stopped = shutdown_wait(pidfd, 0);
    bool result = stopped == 1 && (signalled || !cancelled(cancel)) &&
        shutdown_scope(paths, dir, control, start, pipeline) &&
        shutdown_cleanup(dir, files);
    if (proc >= 0) close(proc);
    close(pidfd);
    return result;
}
