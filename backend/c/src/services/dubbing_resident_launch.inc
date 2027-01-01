/* Shared with the Rust worker. Keep this start lock through receipt
 * publication, and let the Python bridge take its own CUDA locks. */
#include "videoroll/config.h"
#include <pthread.h>
#include <spawn.h>

#define YD_RESIDENT_LOG "voxcpm-resident.log"
#define YD_GPU_DETAIL_CAP 128U

static const char *yd_provider_name(yd_provider provider) {
    return provider == YD_MOSS ? "moss-tts" : "voxcpm2";
}

static bool yd_pause_until(int64_t deadline, const atomic_bool *cancel) {
    while (!cancelled(cancel)) {
        int64_t now = ms_now();
        if (now < 0) return false;
        if (now >= deadline) return true;
        int delay = deadline - now > 100LL ? 100 : (int)(deadline - now);
        if (poll(NULL, 0, delay) < 0 && errno != EINTR) return false;
    }
    return false;
}

static bool yd_child_waitable(void) {
    struct sigaction action;
    return sigaction(SIGCHLD, NULL, &action) == 0 && action.sa_handler == SIG_DFL &&
        !(action.sa_flags & SA_NOCLDWAIT);
}

static pid_t yd_reap(pid_t pid, int *status, int flags) {
    pid_t result;
    do result = waitpid(pid, status, flags); while (result < 0 && errno == EINTR);
    return result;
}

static void *yd_resident_reap(void *arg) {
    pid_t pid = *(pid_t *)arg;
    free(arg);
    int status;
    (void)yd_reap(pid, &status, 0);
    return NULL;
}

static bool yd_reap_in_background(pid_t pid) {
    pid_t *arg = malloc(sizeof(*arg));
    if (!arg) return false;
    *arg = pid;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        if (!rc) rc = pthread_create(&thread, &attr, yd_resident_reap, arg);
        (void)pthread_attr_destroy(&attr);
    }
    if (rc) free(arg);
    return rc == 0;
}

static void yd_kill_child(pid_t pid, int pidfd) {
    int status;
    if (yd_reap(pid, &status, WNOHANG) != 0) return;
    /* This is an unreaped direct child with a single waiter. */
    int rc = pidfd >= 0 ? (int)syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, NULL, 0) : kill(pid, SIGKILL);
    if (rc != 0 && errno != ESRCH) {
        (void)yd_reap_in_background(pid);
        return;
    }
    /* Even SIGKILL cannot immediately interrupt an uninterruptible driver
     * wait. Keep HTTP bounded and leave a waiter on that exact child. */
    if (pidfd >= 0 && shutdown_wait(pidfd, 5000) == 1) (void)yd_reap(pid, &status, 0);
    else if (yd_reap(pid, &status, WNOHANG) == 0) (void)yd_reap_in_background(pid);
}

static bool yd_gpu_probe(int64_t *mib, const atomic_bool *cancel) {
    const char *nvidia_smi = vr_config_nvidia_smi_path();
    struct stat st;
    if (cancelled(cancel) || !yd_child_waitable() || !trusted_entry(nvidia_smi, false, true) ||
            lstat(nvidia_smi, &st) || st.st_uid != 0 || (st.st_mode & 06022U)) return false;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC)) return false;
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;
    int rc = pipefd[0] < 3 || pipefd[1] < 3 || fcntl(pipefd[0], F_SETFL, O_NONBLOCK) < 0 ?
        EINVAL : posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
        if (!rc) rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
        char *argv[] = {(char *)nvidia_smi, "--query-gpu=memory.free", "--format=csv,noheader,nounits", NULL};
        char *env[] = {"LC_ALL=C", NULL};
        if (!rc) rc = posix_spawn(&pid, argv[0], &actions, NULL, argv, env);
        (void)posix_spawn_file_actions_destroy(&actions);
    }
    close(pipefd[1]);
    bool ok = false;
    if (!rc && pid >= 2) {
        char data[8192];
        size_t used = 0;
        bool eof = false;
        int status = 0;
        int64_t begin = ms_now();
        for (;;) {
            int64_t now = ms_now();
            if (cancelled(cancel) || begin < 0 || now < 0 || now - begin >= 8000LL) break;
            if (!eof) {
                if (used == sizeof(data) - 1U) break;
                ssize_t n = read(pipefd[0], data + used, sizeof(data) - 1U - used);
                if (n > 0) { used += (size_t)n; continue; }
                if (n == 0) eof = true;
                else if (errno == EINTR) continue;
                else if (errno != EAGAIN && errno != EWOULDBLOCK) break;
            }
            if (eof) {
                pid_t reaped = yd_reap(pid, &status, WNOHANG);
                if (reaped != 0) {
                    pid = 0;
                    if (reaped < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || memchr(data, 0, used)) break;
                    data[used] = 0;
                    char *newline = strchr(data, '\n');
                    if (newline) *newline = 0;
                    const char *first = data + strspn(data, " \t\r");
                    size_t digits = strspn(first, "0123456789");
                    const char *tail = first + digits;
                    if (!digits || tail[strspn(tail, " \t\r")]) break;
                    errno = 0;
                    long long number = strtoll(first, NULL, 10);
                    if (!errno) { *mib = number; ok = true; }
                    break;
                }
            }
            struct pollfd watch = {.fd = pipefd[0], .events = POLLIN};
            if (poll(eof ? NULL : &watch, eof ? 0U : 1U, 50) < 0 && errno != EINTR) break;
        }
        if (pid > 0) yd_kill_child(pid, -1);
    }
    close(pipefd[0]);
    return ok;
}

static bool yd_gpu_headroom(yd_provider provider, const atomic_bool *cancel,
        char detail[YD_GPU_DETAIL_CAP]) {
    const long long minimum = provider == YD_MOSS ? 24000LL : 12000LL;
    for (unsigned attempt = 0; attempt < 3U; ++attempt) {
        int64_t mib;
        if (yd_gpu_probe(&mib, cancel)) {
            if (mib >= minimum) return true;
            if (detail) (void)snprintf(detail, YD_GPU_DETAIL_CAP,
                "conflict: GPU free VRAM is only %lld MiB; %s residency needs >=%lld MiB",
                (long long)mib, yd_provider_name(provider), minimum);
            return false;
        }
        if (attempt != 2U) {
            int64_t now = ms_now();
            if (now < 0 || !yd_pause_until(now + 2000LL, cancel)) break;
        }
    }
    if (detail) (void)snprintf(detail, YD_GPU_DETAIL_CAP, "conflict: nvidia-smi GPU memory query failed");
    return false;
}

static int yd_fd_ready(int fd, short events, int64_t deadline, const atomic_bool *cancel) {
    while (!cancelled(cancel)) {
        int64_t now = ms_now();
        if (now < 0 || now >= deadline) break;
        int delay = deadline - now > 100LL ? 100 : (int)(deadline - now);
        struct pollfd watch = {.fd = fd, .events = events};
        int rc = poll(&watch, 1, delay);
        if (rc > 0) return watch.revents & (events | POLLHUP) ? 1 : -1;
        if (rc < 0 && errno != EINTR) return -1;
    }
    return 0;
}

static yyjson_val *yd_single_key(yyjson_val *object, const char *name) {
    if (!yyjson_is_obj(object)) return NULL;
    yyjson_val *key, *value, *found = NULL;
    size_t index, count;
    yyjson_obj_foreach(object, index, count, key, value) {
        if (!yyjson_equals_str(key, name)) continue;
        if (found) return NULL;
        found = value;
    }
    return found;
}

static bool yd_ping_reply(const char *bytes, size_t length, pid_t pid, yd_provider *provider) {
    yyjson_doc *doc = yyjson_read(bytes, length, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *result = yd_single_key(root, "result"), *value = yd_single_key(result, "provider");
    yyjson_val *child = yd_single_key(result, "pid"), *loaded = yd_single_key(result, "gpu_loaded");
    yyjson_val *idle = yd_single_key(result, "idle_released");
    bool moss = yyjson_equals_str(value, "moss-tts");
    bool ok = yyjson_is_true(yd_single_key(root, "ok")) && yyjson_is_obj(result) &&
        yyjson_is_uint(child) && yyjson_get_uint(child) == (uint64_t)pid &&
        (moss || yyjson_equals_str(value, "voxcpm2")) && yyjson_is_bool(loaded) && yyjson_is_bool(idle) &&
        (yyjson_is_true(loaded) ? !yyjson_is_true(idle) : moss && yyjson_is_true(idle));
    if (ok) *provider = moss ? YD_MOSS : YD_VOX;
    yyjson_doc_free(doc);
    return ok;
}

typedef enum {YD_PING_RETRY, YD_PING_READY, YD_PING_UNVERIFIED} yd_ping_state;

static yd_ping_state yd_resident_ping(int dir, const yd_shutdown_file *file, pid_t pid,
        yd_provider *provider, const atomic_bool *cancel) {
    static const char request[] = "{\"command\":\"ping\"}\n";
    int64_t now = ms_now();
    if (!file->exists || cancelled(cancel)) return YD_PING_RETRY;
    if (now < 0) return YD_PING_UNVERIFIED;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return YD_PING_UNVERIFIED;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int length = snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/%s", dir, file->name);
    int64_t deadline = now + 400LL;
    yd_ping_state state = YD_PING_UNVERIFIED;
    if (length <= 0 || (size_t)length >= sizeof(addr.sun_path)) goto done;
    /* bind, listen and chmod are separate operations. Recheck the name on
     * our next observation if it changes while this process is warming up. */
    state = YD_PING_RETRY;
    if (!shutdown_same(dir, file, false)) goto done;
    if (connect(fd, (const struct sockaddr *)&addr,
            (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)length + 1U)) != 0) {
        /* AF_UNIX returns EAGAIN when a serial server's backlog is full. */
        if (errno != EAGAIN && errno != EINTR && errno != ENOENT && errno != ECONNREFUSED)
            state = YD_PING_UNVERIFIED;
        goto done;
    }
    /* Verify and use the same stream. Never send a command to an unrelated
     * service, even if it has replaced the pathname with a socket. */
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || size != sizeof(peer) ||
            peer.uid != geteuid() || peer.pid != pid) {
        state = YD_PING_UNVERIFIED;
        goto done;
    }
    if (!shutdown_same(dir, file, false)) goto done;
    size_t used = 0;
    while (used < sizeof(request) - 1U && yd_fd_ready(fd, POLLOUT, deadline, cancel) == 1) {
        ssize_t n = send(fd, request + used, sizeof(request) - 1U - used, MSG_NOSIGNAL);
        if (n > 0) used += (size_t)n;
        else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) goto done;
    }
    if (used != sizeof(request) - 1U) goto done;
    char response[4096];
    used = 0;
    while (used < sizeof(response) && yd_fd_ready(fd, POLLIN, deadline, cancel) == 1) {
        ssize_t n = recv(fd, response + used, sizeof(response) - used, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;
        const char *end = memchr(response + used, '\n', (size_t)n);
        used += (size_t)n;
        if (end) {
            if (end + 1 == response + used && shutdown_same(dir, file, false) &&
                    yd_ping_reply(response, (size_t)(end - response), pid, provider))
                state = YD_PING_READY;
            break;
        }
    }
done:
    close(fd);
    return state;
}

static bool yd_snapshot_files(int dir, yd_shutdown_file files[3]) {
    files[0] = (yd_shutdown_file){.name = YD_SHUTDOWN_SOCKET};
    files[1] = (yd_shutdown_file){.name = YD_SHUTDOWN_LAUNCH};
    files[2] = (yd_shutdown_file){.name = YD_SHUTDOWN_PID};
    return shutdown_snapshot(dir, files, true) && shutdown_snapshot(dir, files + 1, false) &&
        shutdown_snapshot(dir, files + 2, false);
}

typedef enum {YD_RESIDENT_STALE, YD_RESIDENT_MATCHING, YD_RESIDENT_OTHER,
    YD_RESIDENT_TIMEOUT, YD_RESIDENT_EXITED, YD_RESIDENT_UNVERIFIED} yd_observation;

static bool yd_cuda_log(int fd, off_t start, pid_t pid) {
    struct stat st;
    char tail[8192];
    if (start < 0 || fstat(fd, &st) || st.st_size <= start) return false;
    off_t offset = st.st_size - start > (off_t)sizeof(tail) ? st.st_size - (off_t)sizeof(tail) : start;
    ssize_t n;
    do n = pread(fd, tail, (size_t)(st.st_size - offset), offset); while (n < 0 && errno == EINTR);
    if (n <= 0) return false;
    size_t used = (size_t)n;
    for (unsigned lines = 0; used && lines < 8U; ++lines) {
        size_t end = used;
        if (tail[end - 1U] == '\n') --end;
        size_t first = end;
        while (first && tail[first - 1U] != '\n') --first;
        if (!first && offset != start) break; /* partial line at the bounded tail */
        yyjson_doc *doc = yyjson_read(tail + first, end - first, 0);
        yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
        yyjson_val *child = yd_single_key(root, "pid");
        bool match = yyjson_is_uint(child) && yyjson_get_uint(child) == (uint64_t)pid &&
            yyjson_equals_str(yd_single_key(root, "error_code"), "cuda_gpu_not_ready");
        yyjson_doc_free(doc);
        if (match) return true;
        used = first;
    }
    return false;
}

static int yd_open_log(int dir, bool append) {
    struct stat st, opened;
    int pin = openat(dir, YD_RESIDENT_LOG, O_PATH | O_NOFOLLOW | O_CLOEXEC), fd = -1;
    if (pin < 0 && append && errno == ENOENT) {
        fd = openat(dir, YD_RESIDENT_LOG, O_CREAT | O_EXCL | O_NOFOLLOW | O_APPEND | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) return -1;
        if (fstat(fd, &st) == 0 && st.st_uid == geteuid() && st.st_nlink == 1 && secure_meta(&st, false)) return fd;
        close(fd);
        return -1;
    }
    if (pin < 0) return -1;
    if (fstat(pin, &st) == 0 && secure_meta(&st, false) && st.st_uid == geteuid() && st.st_nlink == 1) {
        char path[64];
        (void)snprintf(path, sizeof(path), "/proc/self/fd/%d", pin);
        fd = open(path, (append ? O_RDWR | O_APPEND : O_RDONLY) | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0 && (fstat(fd, &opened) || st.st_dev != opened.st_dev || st.st_ino != opened.st_ino)) {
            close(fd);
            fd = -1;
        }
    }
    close(pin);
    return fd;
}

static bool yd_previous_cuda_exit(int dir, const yd_shutdown_file *launch, pid_t pid) {
    char data[4096];
    size_t length;
    if (!launch->exists || !shutdown_read(dir, launch->name, &launch->stamp, data, sizeof(data), &length)) return false;
    yyjson_doc *doc = yyjson_read(data, length, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *child = yd_single_key(root, "pid"), *offset = yd_single_key(root, "log_start");
    uint64_t start = yyjson_get_uint(offset);
    bool ok = false;
    if (yyjson_is_uint(child) && yyjson_get_uint(child) == (uint64_t)pid &&
            yyjson_is_uint(offset) && start <= INT64_MAX) {
        int fd = yd_open_log(dir, false);
        if (fd >= 0) {
            ok = yd_cuda_log(fd, (off_t)start, pid);
            close(fd);
        }
    }
    yyjson_doc_free(doc);
    return ok;
}

static void yd_log_startup_exit(pid_t pid, bool cuda_exit) {
    fprintf(stderr, "YouDub resident pid %ld exited during startup%s; see %s\n",
        (long)pid, cuda_exit ? " (cuda_gpu_not_ready)" : "", YD_RESIDENT_LOG);
}

static yd_observation yd_observe_existing(const yd_paths *paths, int dir, yd_provider provider,
        const atomic_bool *cancel) {
    yd_shutdown_file files[3];
    pid_t pid;
    if (!yd_snapshot_files(dir, files) || !shutdown_pid(dir, files + 2, files + 1, &pid)) return YD_RESIDENT_UNVERIFIED;
    if (cancelled(cancel)) return YD_RESIDENT_UNVERIFIED;
    if (!pid) return shutdown_socket(dir, files, 0) == YD_SOCKET_DEAD ? YD_RESIDENT_STALE : YD_RESIDENT_UNVERIFIED;
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) return errno == ESRCH && shutdown_socket(dir, files, 0) == YD_SOCKET_DEAD ?
        YD_RESIDENT_STALE : YD_RESIDENT_UNVERIFIED;
    char proc_path[64];
    (void)snprintf(proc_path, sizeof(proc_path), "/proc/%ld", (long)pid);
    int proc = open(proc_path, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    uint64_t ticks = 0;
    int64_t begin = ms_now();
    bool identified = false;
    yd_observation state = YD_RESIDENT_UNVERIFIED;
    while (!cancelled(cancel) && begin >= 0) {
        int stopped = shutdown_wait(fd, 0);
        if (stopped == 1 && shutdown_snapshot(dir, files, true) && shutdown_files_same(dir, files, true) &&
                shutdown_socket(dir, files, 0) == YD_SOCKET_DEAD) {
            state = identified ? YD_RESIDENT_EXITED : YD_RESIDENT_STALE;
            if (identified) yd_log_startup_exit(pid, yd_previous_cuda_exit(dir, files + 1, pid));
            break;
        }
        if (stopped != 0 || !files[1].exists || !files[2].exists ||
                !shutdown_same(dir, files + 1, false) || !shutdown_same(dir, files + 2, false)) break;
        if (proc < 0 || !shutdown_identity(proc, pid, paths, &ticks)) {
            if (shutdown_wait(fd, 0) == 1) continue;
            break;
        }
        identified = true;
        /* The socket appears when the loader finishes; receipt files stay pinned during warm-up. */
        if (!shutdown_snapshot(dir, files, true)) break;
        yd_provider actual = provider;
        yd_ping_state ping = yd_resident_ping(dir, files, pid, &actual, cancel);
        stopped = shutdown_wait(fd, 0);
        if (stopped == 1) continue;
        if (stopped < 0 || ping == YD_PING_UNVERIFIED) break;
        if (ping == YD_PING_READY && shutdown_files_same(dir, files, false) &&
                shutdown_identity(proc, pid, paths, &ticks)) {
            state = actual == provider ? YD_RESIDENT_MATCHING : YD_RESIDENT_OTHER;
            break;
        }
        int64_t now = ms_now();
        if (now < 0) break;
        if (now - begin >= (provider == YD_MOSS ? 1800000LL : 180000LL)) {
            state = YD_RESIDENT_TIMEOUT;
            break;
        }
        if (!yd_pause_until(now + 500LL, cancel)) break;
    }
    if (proc >= 0) close(proc);
    close(fd);
    return state;
}

static const char *const yd_env_keys[] = {"VOXCPM_OPTIMIZE", "VOXCPM_MODEL_DIR", "MOSS_TTS_MODEL_DIR",
    "MOSS_TTS_CODEC_DIR", "VIDEOROLL_RESIDENT_TTS_PROVIDER", "VIDEOROLL_YOUDUB_STATUS_PROTOCOL", "VIDEOROLL_YOUDUB_RUNTIME"};
#define YD_ENV_COUNT (sizeof(yd_env_keys) / sizeof(yd_env_keys[0]))

static char **yd_launch_env(const yd_paths *paths, yd_provider provider, char *owned[YD_ENV_COUNT]) {
    const char *values[YD_ENV_COUNT] = {"false", paths->vox, paths->moss, paths->codec,
        yd_provider_name(provider), "2", paths->runtime};
    size_t count = 0;
    while (environ[count]) ++count;
    char **env = calloc(count + YD_ENV_COUNT + 1U, sizeof(*env));
    if (!env) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t j;
        for (j = 0; j < YD_ENV_COUNT; ++j) {
            size_t length = strlen(yd_env_keys[j]);
            if (!strncmp(environ[i], yd_env_keys[j], length) && environ[i][length] == '=') break;
        }
        if (j == YD_ENV_COUNT) env[n++] = environ[i];
    }
    for (size_t i = 0; i < YD_ENV_COUNT; ++i) {
        if (asprintf(&owned[i], "%s=%s", yd_env_keys[i], values[i]) < 0) {
            owned[i] = NULL;
            free(env);
            return NULL;
        }
        env[n++] = owned[i];
    }
    return env;
}

static bool yd_launch_receipt(int dir, yd_shutdown_file *file, const char *contents) {
    int fd = openat(dir, file->name, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = yd_write_bytes(fd, contents, strlen(contents)) && fsync(fd) == 0;
    file->exists = fstat(fd, &file->stamp) == 0;
    if (close(fd)) ok = false;
    return ok && file->exists && shutdown_same(dir, file, false);
}

typedef struct {
    int pidfd;
    yd_shutdown_file launch, pid_file;
} yd_new_resident;

static bool yd_discard_launch(const yd_paths *paths, int dir, int control, int start,
        int pipeline, const yd_new_resident *launched) {
    yd_shutdown_file files[] = {{.name = YD_SHUTDOWN_SOCKET}, launched->launch, launched->pid_file};
    if (!shutdown_scope(paths, dir, control, start, pipeline) ||
            !shutdown_same(dir, files + 1, false) || !shutdown_same(dir, files + 2, false)) return false;
    int exited = shutdown_wait(launched->pidfd, 0);
    if (exited == 0) {
        if (syscall(SYS_pidfd_send_signal, launched->pidfd, SIGKILL, NULL, 0) != 0 && errno != ESRCH) return false;
        exited = shutdown_wait(launched->pidfd, 5000);
    }
    return exited == 1 && shutdown_snapshot(dir, files, true) &&
        shutdown_scope(paths, dir, control, start, pipeline) && shutdown_cleanup(dir, files);
}

static unsigned yd_launch_resident(const yd_paths *paths, int dir, int control, int start,
        int pipeline, yd_provider provider, const atomic_bool *cancel, yd_new_resident *started, const char **detail) {
    *started = (yd_new_resident){.pidfd = -1};
    *detail = "conflict: YouDub resident startup could not be confirmed";
    char bridge[PATH_MAX];
    if (cancelled(cancel) || !shutdown_scope(paths, dir, control, start, pipeline) || !yd_resident_files_absent(dir) ||
            !yd_child_waitable() || !trusted_installation(paths->python, false, true) || !paths->bridge ||
            !realpath(paths->bridge, bridge) || !trusted_entry(bridge, false, false)) return 409U;
    /* Linux Unix socket bindings require the literal runtime path to fit. */
    if (strlen(paths->runtime) + sizeof("/" YD_SHUTDOWN_SOCKET) > sizeof(((struct sockaddr_un *)0)->sun_path)) {
        *detail = "conflict: YouDub resident socket path is too long";
        return 409U;
    }
    char *owned[YD_ENV_COUNT] = {0};
    char **env = yd_launch_env(paths, provider, owned);
    int gate[2] = {-1, -1}, pidfd = -1;
    int log_fd = -1, null_fd = -1;
    struct stat log_info;
    yd_shutdown_file files[] = {{.name = YD_SHUTDOWN_SOCKET}, {.name = YD_SHUTDOWN_LAUNCH}, {.name = YD_SHUTDOWN_PID}};
    pid_t pid = 0;
    bool released = false;
    unsigned result = 409U;
    if (!env || (log_fd = yd_open_log(dir, true)) < 3 || fstat(log_fd, &log_info) || log_info.st_size < 0 ||
            (null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 3 ||
            socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, gate) || gate[0] < 3 || gate[1] < 3) goto done;
    char *argv[] = {(char *)paths->python, bridge, "--serve", NULL};
    pid = _Fork();
    if (pid == 0) {
        /* Only async-signal-safe operations between forking and exec. The
         * gate closes on exec and prevents an unrecorded GPU launch. */
        if (setsid() < 0 || dup2(null_fd, 0) < 0 || dup2(log_fd, 1) < 0 || dup2(log_fd, 2) < 0 ||
                (gate[1] != 3 && dup3(gate[1], 3, O_CLOEXEC) != 3) ||
                close_range(4U, UINT_MAX, 0)) _exit(126);
        char go;
        ssize_t n;
        do n = read(3, &go, 1U); while (n < 0 && errno == EINTR);
        if (n != 1 || go != '1') _exit(126);
        execve(argv[0], argv, env);
        _exit(127);
    }
    if (pid < 2) goto done;
    close(gate[1]); gate[1] = -1;
    pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0 || cancelled(cancel) || !shutdown_scope(paths, dir, control, start, pipeline) ||
            !yd_resident_files_absent(dir)) goto done;
    char receipt[128], pid_text[32];
    (void)snprintf(receipt, sizeof(receipt), "{\"pid\":%ld,\"log_start\":%lld}\n", (long)pid, (long long)log_info.st_size);
    (void)snprintf(pid_text, sizeof(pid_text), "%ld\n", (long)pid);
    if (!yd_launch_receipt(dir, files + 1, receipt) || !yd_launch_receipt(dir, files + 2, pid_text) || fsync(dir) ||
            !shutdown_scope(paths, dir, control, start, pipeline) || !shutdown_files_same(dir, files, false) ||
            send(gate[0], "1", 1U, MSG_NOSIGNAL) != 1) goto done;
    released = true;
    int exited = shutdown_wait(pidfd, 80);
    if (exited == 1) {
        int status;
        bool cuda_exit = false;
        pid_t child = pid;
        if (yd_reap(pid, &status, WNOHANG) == pid) {
            cuda_exit = WIFEXITED(status) && WEXITSTATUS(status) == 46 &&
                yd_cuda_log(log_fd, log_info.st_size, pid);
            pid = 0;
        }
        yd_log_startup_exit(child, cuda_exit);
        result = 502U;
        *detail = "upstream temporarily unavailable";
        goto done;
    }
    if (exited != 0 || !yd_reap_in_background(pid)) goto done;
    *started = (yd_new_resident){.pidfd = pidfd, .launch = files[1], .pid_file = files[2]};
    pidfd = -1;
    result = 200U;
done:
    if (gate[0] >= 0) close(gate[0]);
    if (gate[1] >= 0) close(gate[1]);
    if (result != 200U) {
        if (pid >= 2) yd_kill_child(pid, pidfd);
        /* The launch lock covers all cooperating writers. Only remove a
         * socket after the new child is dead and the endpoint is inactive. */
        bool socket_known = !released || shutdown_snapshot(dir, files, true);
        if (socket_known && (files[1].exists || files[2].exists) && pidfd >= 0 && shutdown_wait(pidfd, 0) == 1 &&
                shutdown_scope(paths, dir, control, start, pipeline)) (void)shutdown_cleanup(dir, files);
    }
    if (pidfd >= 0) close(pidfd);
    if (null_fd >= 0) close(null_fd);
    if (log_fd >= 0) close(log_fd);
    free(env);
    for (size_t i = 0; i < YD_ENV_COUNT; ++i) free(owned[i]);
    return result;
}
