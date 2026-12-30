/* Private executable only. Exercise the manual writer without a DB preflight
 * or commit, and instrument the real sweep without a runtime test switch. */
#include "../src/services/task_upload.c"
#include "../src/app/abandoned_upload_gc.h"
#include <assert.h>
#include <time.h>

static enum { PRODUCER, REPLACE, REFRESH, CADENCE, STOP } phase;
static int renames, unlinks, sweeps;
static time_t elapsed;
static char *partial;

int __real_flock(int, int);
int __real_unlinkat(int, const char *, int);
int __real_clock_gettime(clockid_t, struct timespec *);

static void check_locked(int parent, const char *name) {
    int fd = openat(parent, name, O_RDWR | O_NOFOLLOW);
    assert(fd >= 0);
    assert(__real_flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    assert(close(fd) == 0);
}

int __wrap_renameat(int parent, const char *name, int dest, const char *output) {
    assert(phase == PRODUCER && parent == dest && *output);
    check_locked(parent, name);
    ++renames;
    /* Force an abort before the producer could enter the DB commit. */
    errno = EIO;
    return -1;
}

int __wrap_unlinkat(int parent, const char *name, int flags) {
    check_locked(parent, name);
    ++unlinks;
    if (phase == CADENCE && elapsed == 0) {
        errno = EIO;
        return -1;
    }
    assert(phase == PRODUCER || (phase == CADENCE && elapsed == 3601));
    return __real_unlinkat(parent, name, flags);
}

int __wrap_flock(int fd, int operation) {
    assert(operation == (LOCK_EX | LOCK_NB));
    int result = __real_flock(fd, operation);
    if (result != 0) return result;
    if (phase == REPLACE) {
        assert(rename(partial, "original") == 0 && rename("replacement", partial) == 0);
    }
    if (phase == REFRESH) assert(futimens(fd, NULL) == 0);
    if (phase == STOP) assert(raise(SIGTERM) == 0);
    return 0;
}

int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    if (phase != CADENCE) return __real_clock_gettime(clock, value);
    if (clock == CLOCK_MONOTONIC) *value = (struct timespec){elapsed, 0};
    else {
        assert(clock == CLOCK_REALTIME);
        const time_t expected[] = {0, 3601, 7500};
        assert(sweeps < 3 && elapsed == expected[sweeps]);
        ++sweeps;
        *value = (struct timespec){200000, 500};
        if (sweeps == 3) assert(raise(SIGINT) == 0);
    }
    return 0;
}

int __wrap_pselect(int nfds, fd_set *r, fd_set *w, fd_set *e,
                   const struct timespec *delay, const sigset_t *mask) {
    assert(phase == CADENCE && !nfds && !r && !w && !e && mask);
    assert(delay->tv_sec == (elapsed == 3601 ? 299 : 300) && !delay->tv_nsec);
    elapsed += delay->tv_sec;
    if (elapsed == 3600) ++elapsed; /* Late attempt shifts the due deadline. */
    assert(elapsed <= 7500);
    return 0;
}

static void put(const char *name, long nsec) {
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    const struct timespec mtime[] = {{0, 0}, {200000 - 86400, nsec}};
    assert(fd >= 0 && write(fd, "x", 1) == 1 && futimens(fd, mtime) == 0 && close(fd) == 0);
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "-v")) {
        /* Executed as ffprobe: the CLOEXEC fd cannot provide this lock. */
        check_locked(AT_FDCWD, argv[argc - 1]);
        puts("{\"streams\":[{\"codec_type\":\"video\"}],\"format\":{\"duration\":\"1\"}}");
        return 0;
    }
    assert(argc == 1);
    (void)umask(0077);
    char storage[] = "upload-test-XXXXXX";
    assert(mkdtemp(storage));
    vr_task_upload *upload = calloc(1, sizeof(*upload));
    assert(upload);
    upload->root = realpath(storage, NULL);
    assert(upload->root && setenv("VIDEOROLL_V2_STORAGE_ROOT", upload->root, 1) == 0);
    assert(chdir(upload->root) == 0); /* Keep replacement names inside this fresh root. */
    upload->kind = TASK_UPLOAD_VIDEO;
    assert(make_uuid(upload->task_id) && make_uuid(upload->file_id));
    strcpy(upload->output_name, "probe.mp4");
    upload->ffprobe = strdup("/proc/self/exe");
    assert(open_upload_paths(upload));
    partial = strdup(upload->temporary_path);
    assert(partial && write(upload->file_descriptor, "x", 1) == 1);
    upload->file_size = 1;
    upload->file_seen = true;
    upload->parser_state = PARSER_DONE;
    const char *detail;
    char *response;
    size_t size;
    assert(vr_task_upload_finish(upload, &response, &size, &detail) == 500 && renames == 1);
    vr_task_upload_abort(upload);
    assert(unlinks == 1 && access(partial, F_OK) != 0);

    phase = REPLACE;
    put(partial, 499);
    put("replacement", 499);
    assert(vr_abandoned_upload_gc_main(true) == 0 && access(partial, F_OK) == 0);
    assert(access("replacement", F_OK) != 0);
    phase = REFRESH;
    assert(vr_abandoned_upload_gc_main(true) == 0 && access(partial, F_OK) == 0);
    assert(unlink(partial) == 0);

    put(partial, 499);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        phase = STOP;
        assert(vr_abandoned_upload_gc_main(true) == 0 && access(partial, F_OK) == 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    phase = CADENCE;
    char boundary[PATH_MAX];
    assert(strlen(partial) < sizeof(boundary));
    strcpy(boundary, partial);
    char *id = strrchr(boundary, '/') + 1;
    *id = *id == '0' ? '1' : '0';
    put(boundary, 500);
    assert(vr_abandoned_upload_gc_main(false) == 0 && sweeps == 3 && unlinks == 3);
    assert(access(partial, F_OK) != 0 && access(boundary, F_OK) == 0);
    free(partial);
    return 0;
}
