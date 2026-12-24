#define _POSIX_C_SOURCE 200809L

#include "videoroll/download_runtime.h"
#include "videoroll/youtube_sources.h"
#include "videoroll/storage.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static vr_download_progress feed(vr_download_progress_reporter *reporter,
                                 const char *line, bool *has_progress,
                                 bool *finished) {
    vr_download_progress progress;
    vr_error error;
    assert(vr_download_progress_reporter_feed(reporter, line, strlen(line),
                                              &progress, has_progress, finished,
                                              &error));
    return progress;
}

static bool parse_i64(const char *text, int64_t *value) {
    char *end = NULL;
    errno = 0;
    long long parsed = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    *value = (int64_t)parsed;
    return true;
}

static bool parse_u32(const char *text, unsigned int *value) {
    int64_t parsed;
    if (!parse_i64(text, &parsed) || parsed < 0 || parsed > UINT32_MAX) return false;
    *value = (unsigned int)parsed;
    return true;
}

static int claim_manual_download(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_download_job_lease lease;
    vr_error error;
    bool claimed = false;
    unsigned int seconds;
    const bool next = strcmp(argv[1], "claim-ordinary-next") == 0;
    if ((next && argc != 4) || (!next && argc != 6) ||
        !parse_u32(argv[next ? 3 : 5], &seconds)) return 2;
    if (!vr_db_pool_open(argv[2], 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "test DB setup failed: %s\n", error.message);
        return 1;
    }
    bool okay = next ? vr_download_claim_ordinary_next(database, seconds, &lease, &claimed, &error)
        : strcmp(argv[1], "claim-ordinary") == 0
        ? vr_download_claim_ordinary(database, argv[3], argv[4], seconds, &lease, &claimed, &error)
        : strcmp(argv[1], "claim-recovery") == 0
        ? vr_download_claim_recovery(database, argv[3], argv[4], seconds, &lease, &claimed, &error)
        : vr_download_claim_manual(database, argv[3], argv[4], seconds, &lease, &claimed, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "download claim failed: %s\n", error.message);
        return 1;
    }
    if (!claimed) {
        puts("{\"claimed\":false}");
        return 0;
    }
    (void)printf("{\"claimed\":true,\"job_id\":\"%s\",\"workflow_id\":\"%s\","
                 "\"task_id\":\"%s\",\"lease_token\":\"%s\","
                 "\"attempts\":%d,\"max_attempts\":%d}\n",
                 lease.job_id, lease.workflow_id, lease.task_id, lease.lease_token,
                 lease.attempts, lease.max_attempts);
    return 0;
}

static int heartbeat_download(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_error error;
    bool held = false;
    unsigned int seconds;
    if (argc != 6 || !parse_u32(argv[5], &seconds)) return 2;
    if (!vr_db_pool_open(argv[2], 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "test DB setup failed: %s\n", error.message);
        return 1;
    }
    bool okay = vr_download_lease_heartbeat(database, argv[3], argv[4], seconds,
                                            &held, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "download heartbeat failed: %s\n", error.message);
        return 1;
    }
    puts(held ? "{\"held\":true}" : "{\"held\":false}");
    return 0;
}

static int run_youtube_attempt(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_download_job_lease lease;
    vr_download_failure_kind failure = VR_DOWNLOAD_FAILURE_NONE;
    vr_config config = {0};
    vr_error error;
    bool claimed = false;
    if (argc != 7) return 2;
    config.download_binary = getenv("VIDEOROLL_V2_YT_DLP");
    config.storage_root = getenv("VIDEOROLL_V2_STORAGE_ROOT");
    config.ffprobe_binary = getenv("VIDEOROLL_V2_FFPROBE");
    if (config.ffprobe_binary == NULL) config.ffprobe_binary = "ffprobe";
    config.youtube_cookie_file = getenv("YOUTUBE_COOKIE_FILE");
    config.youtube_proxy = getenv("YOUTUBE_PROXY");
    config.job_lease_seconds = 180U;
    if (config.download_binary == NULL || config.storage_root == NULL) return 2;
    if (!vr_db_pool_open(argv[2], 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "test DB setup failed: %s\n", error.message);
        return 1;
    }
    bool okay = vr_download_claim_manual(database, argv[3], argv[4], 180U,
                                         &lease, &claimed, &error);
    if (okay && claimed) {
        okay = vr_youtube_download_attempt(database, &config, &lease,
                                            argv[5], argv[6], &failure, &error);
    }
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "download attempt failed: %s\n", error.message);
        return 1;
    }
    (void)printf("{\"claimed\":%s,\"failure\":%d}\n",
                 claimed ? "true" : "false", (int)failure);
    return 0;
}

static int run_youtube_download(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_download_job_lease lease;
    vr_config config = {0};
    vr_error error;
    bool claimed = false;
    char *storage_key = NULL;
    uint64_t size_bytes = 0U;
    int64_t duration_ms = 0;
    if (argc != 7) return 2;
    config.download_binary = getenv("VIDEOROLL_V2_YT_DLP");
    config.storage_root = getenv("VIDEOROLL_V2_STORAGE_ROOT");
    config.ffprobe_binary = getenv("VIDEOROLL_V2_FFPROBE");
    if (config.ffprobe_binary == NULL) config.ffprobe_binary = "ffprobe";
    config.youtube_cookie_file = getenv("YOUTUBE_COOKIE_FILE");
    config.youtube_proxy = getenv("YOUTUBE_PROXY");
    config.job_lease_seconds = 180U;
    if (config.download_binary == NULL || config.storage_root == NULL) return 2;
    if (!vr_db_pool_open(argv[2], 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "test DB setup failed: %s\n", error.message);
        return 1;
    }
    bool okay = vr_download_claim_manual(database, argv[3], argv[4], 180U,
                                         &lease, &claimed, &error);
    if (okay && claimed) {
        okay = vr_youtube_download_run(database, &config, &lease, argv[5], argv[6],
            &storage_key, &size_bytes, &duration_ms, &error);
    }
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "download run failed: %s\n", error.message);
        free(storage_key);
        return 1;
    }
    if (!claimed) {
        puts("{\"claimed\":false}");
        return 0;
    }
    (void)printf("{\"claimed\":true,\"storage_key\":\"%s\","
                 "\"size_bytes\":%llu,\"duration_ms\":%lld}\n",
                 storage_key,
                 (unsigned long long)size_bytes, (long long)duration_ms);
    free(storage_key);
    return 0;
}

static int record_progress(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_download_progress progress = {0};
    vr_error error;
    bool recorded = false;
    int64_t parsed;
    if (argc != 10 || !parse_i64(argv[5], &progress.downloaded_bytes) ||
        !parse_i64(argv[9], &parsed) || parsed < 0 || parsed > 99) return 2;
    progress.percent = (int16_t)parsed;
    if (strcmp(argv[6], "-") != 0) {
        if (!parse_i64(argv[6], &progress.total_bytes)) return 2;
        progress.has_total_bytes = true;
    }
    if (strcmp(argv[7], "-") != 0) {
        char *end = NULL;
        errno = 0;
        progress.speed_bytes_per_second = strtod(argv[7], &end);
        if (errno != 0 || end == argv[7] || *end != '\0' ||
            !isfinite(progress.speed_bytes_per_second)) return 2;
        progress.has_speed_bytes_per_second = true;
    }
    if (strcmp(argv[8], "-") != 0) {
        if (!parse_i64(argv[8], &parsed) || parsed < 0 || parsed > INT32_MAX) return 2;
        progress.eta_seconds = (int32_t)parsed;
        progress.has_eta_seconds = true;
    }
    if (!vr_db_pool_open(argv[2], 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "test DB setup failed: %s\n", error.message);
        return 1;
    }
    bool okay = vr_download_progress_record(database, argv[3], argv[4],
                                             &progress, &recorded, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "progress record failed: %s\n", error.message);
        return 1;
    }
    (void)printf("recorded: %s\n", recorded ? "yes" : "no");
    return 0;
}

/* Test-only global DB maintenance, no execution or external actions. */
static int quarantine_publish(int argc,char **argv) {
    vr_db_pool *database=NULL;
    vr_error error;
    unsigned long changed=0,deferred=0;
    if (argc!=3) return 2;
    if (!vr_db_pool_open(argv[2],1U,10U,&database,&error)) return 1;
    bool okay=vr_worker_quarantine_publish_scoped(database,&changed,&deferred,&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"publish quarantine failed: %s\n",error.message);
        return 1;
    }
    (void)printf("%lu %lu\n",changed,deferred);
    return 0;
}

static int reconcile_exhausted(int argc,char **argv) {
    vr_db_pool *database=NULL;
    vr_error error;
    unsigned long changed=0;
    if (argc!=3) return 2;
    if (!vr_db_pool_open(argv[2],1U,10U,&database,&error)) return 1;
    bool okay=strcmp(argv[1],"requeue-expired-subtitles")==0
        ? vr_worker_requeue_expired_subtitles(database,&changed,&error)
        : strcmp(argv[1],"reclaim-paused-media")==0
        ? vr_worker_reclaim_paused_media(database,&changed,&error)
        : vr_worker_reconcile_exhausted(database,&changed,&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"exhausted reconciliation failed: %s\n",error.message);
        return 1;
    }
    (void)printf("changed: %lu\n",changed);
    return 0;
}

/* Test-only entry for the durable scheduler's already claimed lease. */
static int settle_download(int argc, char **argv) {
    vr_db_pool *database = NULL;
    vr_download_job_lease lease = {0};
    vr_error error;
    int64_t generation;
    if (argc != 9 || !parse_i64(argv[7],&generation) || generation<1 || generation>INT32_MAX ||
        strlen(argv[3])!=36U || strlen(argv[4])!=36U || strlen(argv[5])!=36U ||
        strlen(argv[6])!=36U) return 2;
    (void)snprintf(lease.task_id,sizeof(lease.task_id),"%s",argv[3]);
    (void)snprintf(lease.workflow_id,sizeof(lease.workflow_id),"%s",argv[4]);
    (void)snprintf(lease.job_id,sizeof(lease.job_id),"%s",argv[5]);
    (void)snprintf(lease.lease_token,sizeof(lease.lease_token),"%s",argv[6]);
    lease.generation=(int32_t)generation;
    if (!vr_db_pool_open(argv[2],1U,10U,&database,&error)) return 1;
    bool okay = strcmp(argv[1],"fail")==0 ? vr_download_worker_fail(database,&lease,argv[8],&error)
        : vr_download_worker_defer(database,&lease,strcmp(argv[8],"-")==0?NULL:argv[8],&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"download settlement failed: %s\n",error.message);
        return 1;
    }
    puts("settled: yes");
    return 0;
}

typedef struct { unsigned calls, stop_at; } digest_test_guard;
static bool digest_test_active(void *context, vr_error *error) {
    digest_test_guard *guard = context;
    if (++guard->calls == guard->stop_at) {
        vr_error_set(error,VR_ERROR_CONFLICT,"test lease lost");
        return false;
    }
    return true;
}
static void test_controlled_digest(void) {
    FILE *file = tmpfile();
    assert(file != NULL);
    int fd = fileno(file);
    assert(ftruncate(fd,2*1024*1024+19)==0);
    assert(lseek(fd,7,SEEK_SET)==7);
    vr_error error;
    char digest[65];
    uint64_t size=123;
    digest_test_guard guard={0,2};
    assert(!vr_storage_fd_sha256_controlled(fd,digest,&size,digest_test_active,&guard,&error));
    assert(guard.calls==2 && size==123 && digest[0]==0 && error.code==VR_ERROR_CONFLICT);
    guard=(digest_test_guard){0,0};
    assert(vr_storage_fd_sha256_controlled(fd,digest,&size,digest_test_active,&guard,&error));
    assert(guard.calls==4 && size==2*1024*1024+19 && lseek(fd,0,SEEK_CUR)==7);
    assert(strcmp(digest,"f236c4734114cf12740168ec0cfae36457bfe5c8c4db505a026b97408d2c590a")==0);
    assert(fclose(file)==0);
    puts("PASS: chunked SHA-256 guard cancellation, digest, size and fd offset");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1],"quarantine-publish-scoped")==0) return quarantine_publish(argc,argv);
    if (argc > 1 && (strcmp(argv[1],"reconcile-exhausted")==0 ||
                     strcmp(argv[1],"requeue-expired-subtitles")==0 ||
                     strcmp(argv[1],"reclaim-paused-media")==0)) return reconcile_exhausted(argc,argv);
    if (argc > 1 && (strcmp(argv[1],"fail")==0 || strcmp(argv[1],"defer")==0)) return settle_download(argc,argv);
    if (argc > 1 && strcmp(argv[1], "record") == 0) return record_progress(argc, argv);
    if (argc > 1 && (strcmp(argv[1], "claim") == 0 || strcmp(argv[1], "claim-ordinary") == 0 || strcmp(argv[1], "claim-ordinary-next") == 0 || strcmp(argv[1], "claim-recovery") == 0)) return claim_manual_download(argc, argv);
    if (argc > 1 && strcmp(argv[1], "heartbeat") == 0) return heartbeat_download(argc, argv);
    if (argc > 1 && strcmp(argv[1], "attempt") == 0) return run_youtube_attempt(argc, argv);
    if (argc > 1 && strcmp(argv[1], "run") == 0) return run_youtube_download(argc, argv);
    if (argc != 1) return 2;
    test_controlled_digest();
    vr_error error;
    vr_download_progress_reporter *reporter = NULL;
    bool has_progress, finished;
    assert(vr_download_progress_reporter_create(&reporter, &error));

    vr_download_progress progress = feed(reporter,
        "[download] vr2|1200|6000|NA|2500.0|2| 20.0%", &has_progress, &finished);
    assert(has_progress && !finished);
    assert(progress.downloaded_bytes == 1200 && progress.total_bytes == 6000);
    assert(progress.percent == 20 && progress.has_speed_bytes_per_second);
    assert(progress.speed_bytes_per_second == 2500.0 && progress.eta_seconds == 2);
    (void)feed(reporter, "debug logging nothing", &has_progress, &finished);
    assert(!has_progress && !finished);
    (void)feed(reporter, "vr2|nan|100|NA|NaN|10|10%", &has_progress, &finished);
    assert(!has_progress);
    progress = feed(reporter, "vr2|6000|6000|NA|NA|NA|100.0%", &has_progress, &finished);
    assert(has_progress && progress.percent == 95);
    progress = feed(reporter, "vr2|10|100|NA|NA|NA|10%", &has_progress, &finished);
    assert(has_progress && progress.percent == 95);
    progress = feed(reporter, "vr2| 4 | 0 | 50 | 1.5 | 3 | 5.0% ",
                    &has_progress, &finished);
    assert(has_progress && progress.downloaded_bytes == 4 && progress.has_total_bytes);
    assert(progress.total_bytes == 0 && progress.speed_bytes_per_second == 1.5);
    progress = feed(reporter, "vr2p\t{\"status\":\"retrying\"}\tNA\t[]",
                    &has_progress, &finished);
    assert(has_progress && finished && progress.percent == 0);

    progress = feed(reporter,
        "vr2p\t{\"status\":\"downloading\",\"downloaded_bytes\":50,\"total_bytes\":100}"
        "\t\"video\"\t[{\"filesize\":100},{\"filesize_approx\":50}]",
        &has_progress, &finished);
    assert(has_progress && !finished && progress.downloaded_bytes == 50);
    assert(progress.total_bytes == 150 && progress.percent == 31);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"finished\",\"downloaded_bytes\":100,\"total_bytes\":100}"
        "\t\"video\"\t[{\"filesize\":100},{\"filesize_approx\":50}]",
        &has_progress, &finished);
    assert(has_progress && finished && progress.downloaded_bytes == 100);
    assert(progress.percent == 63);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"downloading\",\"downloaded_bytes\":5,\"total_bytes\":50}"
        "\t\"audio\"\t[{\"filesize\":100},{\"filesize_approx\":50}]",
        &has_progress, &finished);
    assert(has_progress && progress.downloaded_bytes == 105 && progress.percent == 66);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"finished\",\"downloaded_bytes\":50,\"total_bytes\":50}"
        "\t\"audio\"\t[{\"filesize\":100},{\"filesize_approx\":50}]",
        &has_progress, &finished);
    assert(has_progress && finished && progress.downloaded_bytes == 150);
    assert(progress.percent == 95);

    progress = feed(reporter, "vr2p\t{\"status\":\"retrying\"}\tNA\t[]",
                    &has_progress, &finished);
    assert(has_progress && finished && progress.downloaded_bytes == 0 && progress.percent == 0);

    (void)feed(reporter,
        "vr2total\t[{\"format_id\":\"audio\",\"filesize\":2500000},"
        "{\"format_id\":\"video\",\"tbr\":3760.0}]\t161",
        &has_progress, &finished);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"finished\",\"downloaded_bytes\":2500000,\"total_bytes\":2500000}"
        "\t\"audio\"\t[]", &has_progress, &finished);
    assert(has_progress && progress.total_bytes > 75000000 && progress.percent < 10);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"downloading\",\"downloaded_bytes\":10000000,\"total_bytes\":50000000}"
        "\t\"video\"\t[]", &has_progress, &finished);
    assert(has_progress && progress.downloaded_bytes == 12500000);
    assert(progress.total_bytes == 52500000 && progress.percent >= 3 && progress.percent < 95);
    progress = feed(reporter,
        "vr2p\t{\"status\":\"finished\",\"downloaded_bytes\":50000000,\"total_bytes\":50000000}"
        "\t\"video\"\t[]", &has_progress, &finished);
    assert(has_progress && finished && progress.downloaded_bytes == 52500000);
    assert(progress.percent == 95);

    vr_download_progress_reporter_free(reporter);
    puts("PASS: strict lines, split audio/video aggregation, HLS estimate and retry reset");
    return 0;
}
