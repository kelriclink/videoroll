/* One isolated worker iteration. No external executable or platform access. */
#define _POSIX_C_SOURCE 200809L
#include "sau_process_bridge_internal.h"
#include "videoroll/storage.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT 5U

typedef struct {
    vr_db_pool *db;
    const char *marker, *root, *mode;
    int video, status;
    char started[96];
    bool reaped, timed_out;
    atomic_bool cancel;
    const vr_sau_draft_work *claimed;
} fixture;

static bool preflight(void *ctx, const vr_sau_worker_claim_view *view,
                      const atomic_bool *cancel, vr_error *error) {
    fixture *f = ctx;
    const vr_sau_draft_work *work = view->work;
    bool owned = false;
    if (!vr_sau_publish_media_snapshot_draft(f->db, f->marker, work, cancel, &owned, error) || !owned)
        return false;
    char key[128];
    snprintf(key, sizeof(key), "v2/render/%s/fixture.mp4", work->task);
    const char *params[] = {work->job, key, view->stored_credential_sha256};
    vr_db_result *rows = NULL;
    bool ok = vr_db_query_params(f->db,
        "SELECT 1 FROM publish_jobs j JOIN accounts a ON a.id=j.account_id WHERE j.id=$1::uuid"
        " AND j.meta_json->'video'->>'key'=$2 AND a.secrets_encrypted='synthetic-only'"
        " AND encode(sha256(convert_to(a.secrets_encrypted,'UTF8')),'hex')=$3",
        3, params, &rows, error) && vr_db_result_rows(rows) == 1;
    vr_db_result_free(rows);
    if (!ok) return false;
    uint64_t size = 0;
    f->video = vr_storage_open_file(f->root, key, &size, error);
    f->claimed = work;
    /* Hand control to the test after descriptor verification but before
     * taking any start locks. No SQL or program text passes this channel. */
    if (!strcmp(f->mode, "step")) {
        printf("ready %s\n", work->job);
        fflush(stdout);
        if (getchar() != 'g') return false;
    }
    if (!strcmp(f->mode, "rotate")) {
        rows = NULL;
        ok = vr_db_query_params(f->db, "UPDATE accounts SET rotated_at=clock_timestamp() WHERE id=$1::uuid",
                                1, (const char *[]){work->account}, &rows, error);
        vr_db_result_free(rows);
    }
    if (!strcmp(f->mode, "step-process-cancel")) atomic_store(&f->cancel, true);
    return ok && f->video >= 0 && size > 8;
}

static bool mock_browser(fixture *f, const vr_sau_draft_work *work, const char *expected, vr_error *error) {
    const bool timeout_mock = !strcmp(f->mode, "step-process-timeout");
    const bool step = !strncmp(f->mode, "step", 4);
    f->reaped = f->timed_out = false;
    f->started[0] = 0;
    if (!f->claimed || strcmp(work->job, f->claimed->job) || strcmp(work->owner, f->claimed->owner) ||
        (step && atomic_load(&f->cancel))) return false;
    /* Bind wait status to the committed marker of the exact claim. */
    vr_db_result *rows = NULL;
    bool started = vr_db_query_params(f->db,
        "SELECT started_at::text FROM publish_jobs WHERE id=$1::uuid AND started_at IS NOT NULL AND lease_owner=$2",
        2, (const char *[]){work->job, work->owner}, &rows, error) && vr_db_result_rows(rows) == 1;
    const char *stamp = started ? vr_db_result_value(rows, 0, 0, NULL) : NULL;
    if (stamp && strlen(stamp) < sizeof(f->started)) memcpy(f->started, stamp, strlen(stamp) + 1U);
    vr_db_result_free(rows);
    struct timespec deadline;
    if (!f->started[0] || (expected && strcmp(expected, f->started)) ||
        clock_gettime(CLOCK_MONOTONIC, &deadline)) return false;
    deadline.tv_sec += timeout_mock ? 1U : TIMEOUT;
    if (step && atomic_load(&f->cancel)) return false;
    pid_t child = fork();
    if (child < 0) return false;
    if (!child) {
        char header[8];
        if (read(f->video, header, sizeof(header)) != sizeof(header) || memcmp(header + 4, "ftyp", 4))
            _exit(2);
        int fd = open("calls", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
        if (fd < 0 || dprintf(fd, "%s %s\n", work->job, work->platform) < 0 || close(fd)) _exit(3);
        if (timeout_mock) for (;;) pause();
        if (!strcmp(f->mode, "step-process-signal")) raise(SIGTERM);
        _exit(!strcmp(f->mode, "nonzero") ? 1 : 0);
    }
    /* The fixed mock never creates descendants. Only stop the exact
     * unreaped child, and report a timeout only once it has been reaped. */
    for (;;) {
        pid_t waited = waitpid(child, &f->status, WNOHANG);
        if (waited == child) { f->reaped = true; return true; }
        if (waited < 0 && errno != EINTR) return false;
        struct timespec now;
        bool clock_ok = clock_gettime(CLOCK_MONOTONIC, &now) == 0;
        bool canceled = step && atomic_load(&f->cancel);
        bool timed_out = clock_ok && (now.tv_sec > deadline.tv_sec ||
                         (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec));
        if (!clock_ok || canceled || timed_out) {
            if (kill(child, SIGKILL) && errno != ESRCH) return false;
            do { waited = waitpid(child, &f->status, 0); } while (waited < 0 && errno == EINTR);
            f->reaped = waited == child;
            f->timed_out = timed_out && f->reaped && WIFSIGNALED(f->status) && WTERMSIG(f->status) == SIGKILL;
            return clock_ok && !canceled && f->reaped;
        }
        (void)nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
    }
}

static bool observe(void *ctx, const vr_sau_worker_claim_view *view, const char *started,
                    vr_sau_observed_exit *exit, const atomic_bool *cancel, vr_error *error) {
    fixture *f = ctx;
    (void)cancel;
    (void)error;
    if (view->work != f->claimed || !started || strcmp(started, f->started) || !f->reaped) return false;
    if (!strcmp(f->mode, "step-lost")) return false;
    *exit = (vr_sau_observed_exit){.cleanup_confirmed = strcmp(f->mode, "step-process-no-proof") != 0};
    if (f->timed_out) exit->kind = VR_SAU_OBS_TIMEOUT;
    else if (WIFEXITED(f->status)) { exit->kind = VR_SAU_OBS_EXIT; exit->exit_code = WEXITSTATUS(f->status); }
    else if (WIFSIGNALED(f->status)) { exit->kind = VR_SAU_OBS_SIGNAL; exit->signal = WTERMSIG(f->status); }
    else return false;
    return true;
}

static bool simulate(void *ctx, const vr_sau_draft_work *work, const char *started, vr_error *error) {
    fixture *f = ctx;
    if (!started || !mock_browser(f, work, started, error)) return false;
    if (!strcmp(f->mode, "step-cancel")) atomic_store(&f->cancel, true);
    return true;
}

static bool steps(fixture *f, vr_error *error) {
    const vr_sau_step_ops ops = {preflight, simulate, observe, f};
    const char *names[] = {"held", "idle", "ack", "rejected", "settled", "verify"};
    atomic_init(&f->cancel, false);
    for (unsigned i = 0; i < 16; ++i) {
        vr_sau_step_result result = vr_sau_publish_step_draft(f->db, f->marker, TIMEOUT, &ops, &f->cancel, error);
        if (f->video >= 0) close(f->video);
        f->video = -1;
        f->claimed = NULL;
        puts(names[result]);
        fflush(stdout);
        if (result == VR_SAU_STEP_HELD || result == VR_SAU_STEP_IDLE || result == VR_SAU_STEP_VERIFY) return true;
    }
    return false;
}

static bool tick(fixture *f, vr_error *error) {
    vr_sau_draft_claim_result result;
    vr_sau_draft_work work;
    vr_sau_worker_claim_proof *proof = NULL;
    if (!vr_sau_publish_next_observed_draft(f->db, f->marker, TIMEOUT, NULL, &result, &work, &proof, error))
        return false;
    if (result == VR_SAU_DRAFT_EMPTY || result == VR_SAU_DRAFT_ACKNOWLEDGED) {
        puts(result == VR_SAU_DRAFT_EMPTY ? "idle" : "ack");
        return true;
    }
    if (result != VR_SAU_DRAFT_CLAIMED) return false;
    if (!strcmp(f->mode, "crash-claimed")) raise(SIGKILL);
    bool ok;
    if (!work.account_valid) {
        ok = vr_sau_publish_finish_draft(f->db, f->marker, &work, VR_SAU_DRAFT_BEFORE_ACCOUNT, NULL, error);
    } else if (!vr_sau_worker_mark_started_draft(f->db, f->marker, proof, TIMEOUT, preflight, f, NULL, error)) {
        /* Only settle a known injected rejection, never an ambiguous marker commit. */
        ok = !strcmp(f->mode, "rotate") && f->video >= 0 &&
             vr_sau_publish_finish_draft(f->db, f->marker, &work, VR_SAU_DRAFT_BEFORE_FENCE, NULL, error);
    } else {
        ok = mock_browser(f, &work, NULL, error);
        if (ok && !strcmp(f->mode, "crash-started")) raise(SIGKILL);
        if (ok) ok = vr_sau_worker_finish_observed_draft(f->db, f->marker, proof, observe, f, NULL, error);
    }
    if (f->video >= 0) close(f->video);
    vr_sau_worker_claim_proof_free(proof);
    if (ok) puts(work.job);
    return ok;
}

int main(int argc, char **argv) {
    char root[128], db[256];
    const char prefix[] = "/tmp/vr-sau-recovery-";
    struct stat st;
    if ((argc != 3 && argc != 5) || !getcwd(root, sizeof(root)) || strncmp(root, prefix, sizeof(prefix)-1) ||
        strspn(root, "/abcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(root) ||
        stat(".", &st) || st.st_uid != geteuid() || (st.st_mode & 077) ||
        lstat("pg", &st) || !S_ISDIR(st.st_mode) || lstat("pg/.s.PGSQL.5432", &st) || !S_ISSOCK(st.st_mode))
        return 2;
    snprintf(db, sizeof(db), "host=%s/pg dbname=postgres user=postgres port=5432", root);
    fixture f = {.marker = argv[1], .root = root, .mode = argv[2], .video = -1};
    vr_error error = {0};
    bool ok = vr_db_pool_open(db, 1, 3, &f.db, &error);
    if (ok && argc == 5 && !strcmp(f.mode, "admit")) {
        char *body = NULL;
        int status = vr_sau_publish_admit_draft(f.db, true, f.marker, argv[3], argv[4], strlen(argv[4]),
                                                 NULL, &body, &error);
        printf("[%d,%s]\n", status, body ? body : "null");
        free(body);
        ok = status == 200 || status == 409;
    } else if (ok) {
        bool step = !strcmp(f.mode, "step") || !strcmp(f.mode, "step-lost") ||
                    !strcmp(f.mode, "step-cancel") || !strcmp(f.mode, "step-resume") ||
                    !strncmp(f.mode, "step-process-", sizeof("step-process-") - 1U);
        ok = argc == 3 && (step ? steps(&f, &error) : tick(&f, &error));
    }
    if (!ok) fprintf(stderr, "SAU fixture %s failed: %s\n", f.mode, error.message);
    if (f.db) vr_db_pool_close(f.db);
    return ok ? 0 : 1;
}
