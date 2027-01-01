#define _POSIX_C_SOURCE 200809L

#include "videoroll/contracts.h"
#include "videoroll/config.h"
#ifdef VR_HAVE_BACKEND_LIBRARIES
#include "videoroll/admin_auth.h"
#include "videoroll/task_read.h"
#include <sys/resource.h>
#include "app/download_worker.h"
#include "app/background_worker.h"
#include "services/dubbing_worker.h"
#include "videoroll/db.h"
#include "videoroll/catalog_dns.h"
#include "videoroll/download_reuse.h"
#include "videoroll/download_runtime.h"
#include "videoroll/http_server.h"
#include "videoroll/historical_p2_render.h"
#include "videoroll/outbox_audit.h"
#include "videoroll/outbox_publish_cleanup_dispatch.h"
#include "videoroll/publish_timeout.h"
#include "videoroll/render_recovery.h"
#include "videoroll/social_publish_reconcile.h"
#include "videoroll/sau_check_worker.h"
#include "videoroll/social_accounts.h"
#include "app/social_handoff.h"
#include "videoroll/storage_integrity.h"
#include "videoroll/storage_retention.h"
#include "videoroll/terminal_cleanup_scan.h"
#include "videoroll/bili_p2_admission.h"
#include "videoroll/native_subtitle_lease.h"
#include "videoroll/subtitle_external.h"
#include "videoroll/render_dispatch.h"
#include "videoroll/render_subtitles.h"
#include "videoroll/youtube_sources.h"
#include "app/abandoned_upload_gc.h"
#include "app/bili_auto_append.h"
#include "app/bili_p2_reconcile.h"
#include "app/bili_subtitle_reconcile.h"
#include "app/outbox_adopt.h"
#include "app/standalone_preflight.h"
#include "app/render_receipt_worker.h"
#include "app/task_ownership_audit.h"
#include "app/vr_workflow_audit.h"
#include "app/worker_group.h"
#include "app/youtube_home_worker.h"
#include "app/youtube_subscription_worker.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef VR_HAVE_BACKEND_LIBRARIES
#include <errno.h>
#include <signal.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#endif

#ifndef VR_VERSION
#define VR_VERSION "dev"
#endif

static void print_usage(const char *program) {
    (void)printf("VideoRoll C backend %s\n", VR_VERSION);
    (void)printf("Usage:\n");
    (void)printf("  %s --help\n", program);
    (void)printf("  %s --version\n", program);
    (void)printf("  %s contract-audit [--json] [--require-verified]\n", program);
    (void)printf("  %s contract-route METHOD PATH\n", program);
    (void)printf("  %s config-check\n", program);
    (void)printf("  %s api\n", program);
    (void)printf("  %s render-tick\n", program);
    (void)printf("  %s render-receipt-worker\n", program);
    (void)printf("  %s bili-auto-append-tick\n", program);
    (void)printf("  %s bili-p2-reconcile-tick\n", program);
    (void)printf("  %s bili-p2-reconcile-worker\n", program);
    (void)printf("  %s bili-subtitle-reconcile-tick\n", program);
    (void)printf("  %s bili-subtitle-reconcile-worker\n", program);
    (void)printf("  %s historical-p2-tick\n", program);
    (void)printf("  %s historical-p2-worker\n", program);
    (void)printf("  %s historical-p2-reconcile-tick\n", program);
    (void)printf("  %s download-reuse TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-manual-enqueued-reuse TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-ordinary-reuse TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-ordinary-run TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-ordinary-tick\n", program);
    (void)printf("  %s download-ordinary-local-worker\n", program);
    (void)printf("  %s download-ordinary-local-pool\n", program);
    (void)printf("  %s worker-group ROLE [ROLE...]\n", program);
    (void)printf("  %s download-worker\n", program);
    (void)printf("  %s subtitle-worker\n", program);
    (void)printf("  %s render-worker\n", program);
    (void)printf("  %s subtitle-snapshot-tick TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s subtitle-tick TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s dubbing-worker\n", program);
    (void)printf("  %s publish-worker\n", program);
    (void)printf("  %s outbox-worker\n", program);
    (void)printf("  %s publish-batch-settle TASK_ID BATCH_ID\n", program);
    (void)printf("  %s dubbing-tick TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s render-ass TASK_ID WORKFLOW_ID [--overlay-band]\n", program);
    (void)printf("  %s render-dispatch-tick [TASK_ID WORKFLOW_ID]\n", program);
    (void)printf("  %s render-local-tick [TASK_ID WORKFLOW_ID]\n", program);
    (void)printf("  %s worker-maintenance\n", program);
    (void)printf("  %s worker-maintenance-with-reboot-recovery\n", program);
    (void)printf("  %s worker-maintenance-tick\n", program);
    (void)printf("  %s storage-retention-worker\n", program);
    (void)printf("  %s storage-retention-tick\n", program);
    (void)printf("  %s terminal-cleanup-worker\n", program);
    (void)printf("  %s terminal-cleanup-tick\n", program);
    (void)printf("  %s storage-integrity-audit [--after KEY] [--limit N] [--max-hash-mib N] [--directory KEY]\n", program);
    (void)printf("  %s auth-login-limit-gc\n", program);
    (void)printf("  %s auth-login-limit-gc-tick\n", program);
    (void)printf("  %s abandoned-upload-gc\n", program);
    (void)printf("  %s abandoned-upload-gc-tick\n", program);
    (void)printf("  %s source-tick\n", program);
    (void)printf("  %s youtube-subscription-worker\n", program);
    (void)printf("  %s youtube-home-worker\n", program);
    (void)printf("  %s scan-youtube-home-due\n", program);
    (void)printf("  %s publish-cleanup-worker\n", program);
    (void)printf("  %s task-summary-worker | task-summary-tick\n", program);
    (void)printf("  %s publish-reconcile-worker | publish-reconcile-tick\n", program);
    (void)printf("  %s publish-cleanup-tick\n", program);
    (void)printf("  %s publish-batch-finished-worker\n", program);
    (void)printf("  %s publish-batch-finished-tick\n", program);
    (void)printf("  %s publish-timeout-worker\n", program);
    (void)printf("  %s publish-timeout-tick\n", program);
    (void)printf("  %s social-reconcile-worker\n", program);
    (void)printf("  %s social-reconcile-tick\n", program);
    (void)printf("  %s workflow-audit [--consumers STAGE,...]\n", program);
    (void)printf("  %s outbox-audit [--require-ready]\n", program);
    (void)printf("  %s standalone-preflight [--startup]\n", program);
    (void)printf("  %s outbox-adopt --quiesced [--sau-ready]\n", program);
    (void)printf("  %s task-ownership-bulk [--after UUID] [--limit N] [--apply --quiesced --plan-token TOKEN]\n", program);
    (void)printf("  %s task-ownership-adopt --task UUID --quiesced [--resume] [--stopped-run UUID]...\n", program);
    (void)printf("  %s task-ownership-audit [--after <UUID>] [--limit <LIMIT>]\n", program);
    (void)printf("  %s worker-reboot-recovery-tick\n", program);
    (void)printf("  %s recover-failed-subtitle JOB_ID\n", program);
    (void)printf("  %s recover-failed-dubbing JOB_ID\n", program);
    (void)printf("  %s download-recovery-checkpoint TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-recovery-tick TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s download-recovery-run TASK_ID WORKFLOW_ID\n", program);
    (void)printf("  %s service bilibili-publisher|subtitle-service|youtube-ingest|egress-gateway|social-publisher|desktop-authorizer\n", program);
}

static int print_contract_audit(bool json, bool require_verified) {
    static const char *const methods[] = {"GET", "POST", "PUT", "DELETE", "PATCH", "WEBSOCKET"};
    const size_t method_count = sizeof(methods) / sizeof(methods[0]);
    size_t method_index;
    size_t route_index;
    size_t partial = 0U;
    size_t implemented = 0U;
    size_t verified = 0U;
    size_t service_adapters = 0U;

    for (route_index = 0U; route_index < vr_legacy_route_count; ++route_index) {
        implemented += strcmp(vr_legacy_routes[route_index].c_migration_status, "implemented") == 0;
        partial += strcmp(vr_legacy_routes[route_index].c_migration_status, "partial") == 0;
        verified += strcmp(vr_legacy_routes[route_index].contract_status, "verified") == 0;
        service_adapters += vr_legacy_routes[route_index].service_native_adapter;
    }
    if (json) {
        (void)printf("{\"legacy_routes\":%zu,\"implemented\":%zu,\"partial\":%zu,"
                     "\"verified\":%zu,\"service_adapters\":%zu}\n",
                     vr_legacy_route_count, implemented, partial, verified, service_adapters);
    } else {
        (void)printf("legacy routes: %zu\n", vr_legacy_route_count);
        (void)printf("  C implemented: %zu\n", implemented);
        (void)printf("  C partial: %zu\n", partial);
        (void)printf("  contract verified: %zu\n", verified);
        (void)printf("  internal service allow-list: %zu\n", service_adapters);
        for (method_index = 0U; method_index < method_count; ++method_index) {
            size_t count = 0U;
            for (route_index = 0U; route_index < vr_legacy_route_count; ++route_index) {
                if (strcmp(vr_legacy_routes[route_index].method, methods[method_index]) == 0) {
                    ++count;
                }
            }
            (void)printf("  %-9s %zu\n", methods[method_index], count);
        }
    }
    if (fflush(stdout) != 0 || ferror(stdout)) return 1;
    if (require_verified && verified == 0U) {
        fputs("contract-audit: no verified legacy contracts; release evidence required\n", stderr);
        return 1;
    }
    return 0;
}

static int config_check(void) {
    vr_config config;
    vr_error error;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "configuration error: %s\n", error.message);
        return 2;
    }
    if(config.http_socket_path)
        (void)printf("configuration valid: exclusive filesystem socket=%s workers=%u secure_cookies=%s\n",
                     config.http_socket_path,(unsigned int)config.worker_count,
                     config.secure_cookies ? "true" : "false");
    else
        (void)printf("configuration valid: bind=%s:%u workers=%u secure_cookies=%s\n",
                     config.bind_host,(unsigned int)config.bind_port,(unsigned int)config.worker_count,
                     config.secure_cookies ? "true" : "false");
    return 0;
}

static int run_role(const char *service_role) {
    vr_config config;
    vr_error error;
    const bool egress = strcmp(service_role,"egress_gateway") == 0;
    const bool sau = strcmp(service_role,"social_publisher") == 0;
    const bool desktop = strcmp(service_role, "desktop_authorizer") == 0;
    const bool configured = egress ? vr_config_load_egress(&config, &error)
        : sau ? vr_config_load_sau_readonly(&config, &error)
        : desktop ? vr_config_load_desktop_authorizer(&config, &error)
        : vr_config_load(&config, &error);
    if (!configured || ((!strcmp(service_role,"bilibili_publisher") || !strcmp(service_role,"subtitle_service") ||
         !strcmp(service_role,"youtube_ingest")) && !vr_config_validate_service_bind(&config,&error))) {
        (void)fprintf(stderr, "configuration error: %s\n", error.message);
        return 2;
    }
#ifdef VR_HAVE_BACKEND_LIBRARIES
    if (egress) {
        if (vr_http_server_run(&config,NULL,service_role,&error) != 0) {
            (void)fprintf(stderr,"HTTP server error: %s\n",error.message);
            return 1;
        }
        return 0;
    }
    vr_db_pool *database = NULL;
    if (!vr_db_pool_open_recovering(config.database_url, desktop ? 2U : 12U, 10U,
                                    &database, &error)) {
        (void)fprintf(stderr, "database error: %s\n", error.message);
        return 1;
    }
    if (vr_http_server_run(&config, database, service_role, &error) != 0) {
        vr_youtube_sources_wait_background();
        (void)fprintf(stderr, "HTTP server error: %s\n", error.message);
        vr_db_pool_close(database);
        return 1;
    }
    vr_youtube_sources_wait_background();
    vr_db_pool_close(database);
    return 0;
#else
    (void)config;
    (void)service_role;
    (void)fprintf(stderr,
                  "HTTP service requires a build with VR_WITH_BACKEND_LIBRARIES=ON "
                  "(CMake) or VR_WITH_BACKEND_LIBRARIES=1 (Make)\n");
    return 2;
#endif
}

static const char *service_name(const char *argument) {
    if (strcmp(argument, "bilibili-publisher") == 0) return "bilibili_publisher";
    if (strcmp(argument, "subtitle-service") == 0) return "subtitle_service";
    if (strcmp(argument, "youtube-ingest") == 0) return "youtube_ingest";
    if (strcmp(argument, "egress-gateway") == 0) return "egress_gateway";
    if (strcmp(argument, "social-publisher") == 0) return "social_publisher";
    if (strcmp(argument, "desktop-authorizer") == 0) return "desktop_authorizer";
    return NULL;
}

static int render_tick(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database = NULL;
    size_t settled = 0U;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "configuration error: %s\n", error.message);
        return 2;
    }
    /* The scan retains one result while the receipt handler uses a second connection. */
    if (!vr_db_pool_open(config.database_url, 2U, 10U, &database, &error)) {
        (void)fprintf(stderr, "database error: %s\n", error.message);
        return 1;
    }
    bool okay = vr_render_recovery_tick(database, config.storage_root, &settled, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "render tick error: %s\n", error.message);
        return 1;
    }
    (void)printf("settled render receipts: %zu\n", settled);
    return 0;
#else
    (void)fprintf(stderr, "render-tick requires a build with backend libraries\n");
    return 2;
#endif
}

static int historical_p2_reconcile_tick(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error = {0};
    vr_db_pool *database = NULL;
    unsigned long changed = 0;
    if (!vr_config_load(&config, &error) ||
        !vr_db_pool_open(config.database_url, 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "historical P2 recovery setup: %s\n", error.message);
        return 1;
    }
    bool ok = vr_bili_p2_reconcile_historical_stale(database, &config, &changed, &error);
    vr_db_pool_close(database);
    if (!ok) {
        (void)fprintf(stderr, "historical P2 recovery: %s\n", error.message);
        return 1;
    }
    (void)printf("historical P2 claims marked unknown: %lu\n", changed);
    return 0;
#else
    (void)fprintf(stderr, "historical-p2-reconcile-tick requires a build with backend libraries\n");
    return 2;
#endif
}

static int historical_p2_tick(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database = NULL;
    bool processed = false;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "configuration error: %s\n", error.message);
        return 2;
    }
    /* The encoder renews its lease through a second pool connection. */
    if (!vr_db_pool_open(config.database_url, 2U, 10U, &database, &error)) {
        (void)fprintf(stderr, "database error: %s\n", error.message);
        return 1;
    }
    bool okay = vr_historical_p2_render_tick(database, config.storage_root,
        config.ffmpeg_binary, config.ffprobe_binary, &processed, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "historical P2 tick error: %s\n", error.message);
        return 1;
    }
    (void)printf("historical P2 operation processed: %s\n", processed ? "yes" : "no");
    return 0;
#else
    (void)fprintf(stderr, "historical-p2-tick requires a build with backend libraries\n");
    return 2;
#endif
}

static int download_reuse(const char *task_id, const char *workflow_id, bool recovery, bool worker, bool transfer, bool ordinary) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database = NULL;
    bool settled;
    if (!vr_config_load(&config, &error) ||
        !vr_db_pool_open(config.database_url, 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "download reuse setup: %s\n", error.message);
        return 1;
    }
    bool okay = ordinary ? (transfer ? vr_download_ordinary_run(database,&config,task_id,workflow_id,&settled,&error)
                                   : vr_download_ordinary_reuse(database,&config,task_id,workflow_id,&settled,&error))
                 : transfer ? vr_download_recovery_run(database,&config,task_id,workflow_id,&settled,&error)
                 : worker ? vr_download_recovery_tick(database,&config,task_id,workflow_id,&settled,&error)
                 : recovery ? vr_download_recovery_checkpoint(database, &config, task_id, workflow_id, &settled, &error)
                         : vr_download_reuse(database, &config, task_id, workflow_id, &settled, &error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr, "download reuse: %s\n", error.message);
        return 1;
    }
    (void)printf("%s download settled: %s\n", ordinary ? "ordinary" : recovery ? "recovery" : "manual", settled ? "yes" : "no");
    return 0;
#else
    (void)task_id;
    (void)workflow_id;
    (void)recovery;
    (void)worker;
    (void)transfer;
    (void)ordinary;
    (void)fprintf(stderr, "download-reuse requires a build with backend libraries\n");
    return 2;
#endif
}

static int download_manual_enqueued_reuse(const char *task_id,const char *workflow_id) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database=NULL;
    bool settled=false;
    if (!vr_config_load(&config,&error) ||
        !vr_db_pool_open(config.database_url,1U,10U,&database,&error)) {
        (void)fprintf(stderr,"manual enqueued reuse setup: %s\n",error.message);
        return 1;
    }
    bool okay=vr_download_manual_enqueued_reuse(database,&config,task_id,workflow_id,&settled,&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"manual enqueued reuse: %s\n",error.message);
        return 1;
    }
    (void)printf("manual enqueued download settled: %s\n",settled?"yes":"no");
    return 0;
#else
    (void)task_id;(void)workflow_id;
    (void)fprintf(stderr,"manual enqueued reuse requires backend libraries\n");
    return 2;
#endif
}

static int download_ordinary_tick(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database=NULL;
    bool processed=false, settled=false;
    if (!vr_config_load(&config,&error) ||
        !vr_db_pool_open(config.database_url,1U,10U,&database,&error)) {
        (void)fprintf(stderr,"ordinary download tick setup: %s\n",error.message);
        return 1;
    }
    bool okay=vr_download_ordinary_tick(database,&config,&processed,&settled,&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"ordinary download tick: %s\n",error.message);
        return 1;
    }
    (void)printf("ordinary download processed: %s; settled: %s\n",
                 processed?"yes":"no",settled?"yes":"no");
    return 0;
#else
    (void)fprintf(stderr,"download-ordinary-tick requires a build with backend libraries\n");
    return 2;
#endif
}

#ifdef VR_HAVE_BACKEND_LIBRARIES
static volatile sig_atomic_t maintenance_stopping;

static void stop_maintenance(int signal_number) {
    (void)signal_number;
    maintenance_stopping = 1;
}

static bool quarantine_expired_publish(vr_db_pool *database, unsigned long *changed, vr_error *error) {
    unsigned long deferred = 0UL;
    bool okay = vr_worker_quarantine_publish_scoped(database, changed, &deferred, error);
    if (deferred) {
        (void)fprintf(stderr, "publish quarantine deferred: %lu; verify original receipts and batches before retry\n",
                      deferred);
    }
    return okay;
}

/* Preserve the Rust order and try independent stages even if one fails. */
static int run_maintenance_stages(vr_db_pool *database, bool resident) {
    static const struct {
        const char *label;
        bool (*run)(vr_db_pool *, unsigned long *, vr_error *);
    } stages[] = {
        {"expired subtitle requeue", vr_worker_requeue_expired_subtitles},
        {"paused media reclaim", vr_worker_reclaim_paused_media},
        {"expired publish quarantine", quarantine_expired_publish},
        {"exhausted job reconcile", vr_worker_reconcile_exhausted},
        {"translation trace reap", vr_worker_reap_translation_traces}
    };
    int status = 0;
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
        if (resident && maintenance_stopping) break;
        unsigned long changed = 0UL;
        vr_error error = {0};
        if (!stages[i].run(database, &changed, &error)) {
            (void)fprintf(stderr, "%s: %s\n", stages[i].label, error.message);
            status = 1;
        } else if (!resident || changed > 0UL) {
            (void)printf("%s: %lu\n", stages[i].label, changed);
            if (resident) (void)fflush(stdout);
        }
    }
    return status;
}

static int run_login_limit_gc(vr_db_pool *database, bool resident) {
    if (resident && maintenance_stopping) return 0;
    vr_error error = {0};
    unsigned long removed = 0UL;
    if (!vr_admin_collect_expired_login_limits(database, &removed, &error)) {
        (void)fprintf(stderr, "expired authentication buckets: %s\n", error.message);
        return 1;
    }
    if (!resident || removed > 0UL) {
        (void)printf("expired authentication buckets removed: %lu\n", removed);
        if (resident) (void)fflush(stdout);
    }
    return 0;
}

static int run_publish_cleanup(vr_db_pool *database, bool resident) {
    static vr_publish_cleanup_cursor cursor;
    vr_error error = {0};
    size_t acknowledged = 0U;
    bool okay = vr_outbox_publish_cleanup_tick(database, &cursor,
        resident ? &maintenance_stopping : NULL, &acknowledged, &error);
    if (!resident || acknowledged) {
        (void)printf("publish cleanup events acknowledged: %zu\n", acknowledged);
        if (resident) (void)fflush(stdout);
    }
    if (!okay) (void)fprintf(stderr, "publish cleanup incomplete: %s\n", error.message);
    return okay ? 0 : 1;
}

static int run_publish_batch_finished(vr_db_pool *database, bool resident) {
    static vr_publish_outbox_cursor cursor;
    vr_error error = {0};
    size_t acknowledged = 0U;
    bool okay = vr_outbox_batch_finished_tick(database, &cursor,
        resident ? &maintenance_stopping : NULL, &acknowledged, &error);
    if (!resident || acknowledged) {
        (void)printf("publish batch finished events acknowledged: %zu\n", acknowledged);
        if (resident) (void)fflush(stdout);
    }
    if (!okay) (void)fprintf(stderr, "publish batch finished incomplete: %s\n", error.message);
    return okay ? 0 : 1;
}

/* Block stop signals across the flag check; pselect unblocks them while
 * waiting, so a signal just before the wait cannot be lost. */
static bool wait_maintenance(struct timespec deadline, const sigset_t *stop_signals) {
    sigset_t previous;
    if (sigprocmask(SIG_BLOCK, stop_signals, &previous) != 0) return false;
    bool okay = true;
    while (!maintenance_stopping) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            okay = false;
            break;
        }
        struct timespec delay = {deadline.tv_sec - now.tv_sec, deadline.tv_nsec - now.tv_nsec};
        if (delay.tv_nsec < 0) {
            --delay.tv_sec;
            delay.tv_nsec += 1000000000L;
        }
        if (delay.tv_sec < 0 || (delay.tv_sec == 0 && delay.tv_nsec == 0)) break;
        if (pselect(0, NULL, NULL, NULL, &delay, &previous) < 0 && errno != EINTR) {
            okay = false;
            break;
        }
    }
    return sigprocmask(SIG_SETMASK, &previous, NULL) == 0 && okay;
}

static int run_reboot_recovery(vr_db_pool *database) {
    vr_error error = {0};
    unsigned long changed = 0UL;
    if (!vr_worker_recover_after_reboot(database, &changed, &error)) {
        (void)fprintf(stderr, "previous-boot recovery: %s\n", error.message);
        return 1;
    }
    (void)printf("previous-boot recovery: %lu\n", changed);
    (void)fflush(stdout);
    return 0;
}

static bool worker_signals(sigset_t *signals) {
    struct sigaction stop = {.sa_handler = stop_maintenance};
    return sigemptyset(&stop.sa_mask) == 0 && sigemptyset(signals) == 0 &&
           sigaddset(signals,SIGINT) == 0 && sigaddset(signals,SIGTERM) == 0 &&
           sigaction(SIGINT,&stop,NULL) == 0 && sigaction(SIGTERM,&stop,NULL) == 0 &&
           sigprocmask(SIG_UNBLOCK,signals,NULL) == 0;
}

static int run_resident_worker(const vr_config *config, const char *label, time_t period,
                               size_t connections, int (*maintenance_tick)(vr_db_pool *, bool),
                               void (*resident_tick)(vr_db_pool *, const vr_config *, void *),
                               void *context, int (*run_startup)(vr_db_pool *)) {
    enum { CONNECT_RETRY_SECONDS = 5 };
    sigset_t stop_signals;
    if (!worker_signals(&stop_signals)) {
        perror("worker maintenance signals");
        return 1;
    }
    struct timespec next;
    if (clock_gettime(CLOCK_MONOTONIC, &next) != 0) {
        perror("worker maintenance clock");
        return 1;
    }
    while (!maintenance_stopping) {
        /* Tokio Skip allows one overdue tick, then resumes aligned slots. */
        if (resident_tick != NULL) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                perror("worker clock");
                return 1;
            }
            time_t elapsed = now.tv_sec - next.tv_sec - (now.tv_nsec < next.tv_nsec ? 1 : 0);
            next.tv_sec += (elapsed / period + 1) * period;
        }
        vr_error error = {0};
        vr_db_pool *database = NULL;
        /* A fresh pool each tick: the pool discards failed sockets
         * but does not refill them. Do not replay an attempted write here. */
        bool connected = vr_db_pool_open(config->database_url, connections, 10U, &database, &error);
        if (connected) {
            if (run_startup && !maintenance_stopping) {
                /* First usable connection only; report failure without replay. */
                (void)run_startup(database);
                run_startup = NULL;
            }
            if (!maintenance_stopping) {
                if (resident_tick != NULL) resident_tick(database, config, context);
                else (void)maintenance_tick(database, true);
            }
            vr_db_pool_close(database);
        } else if (!maintenance_stopping) {
            (void)fprintf(stderr, "%s setup: %s\n", label, error.message);
        }
        if (maintenance_stopping) break;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            perror("worker maintenance clock");
            return 1;
        }
        if (connected && resident_tick == NULL) {
            /* Skip missed slots rather than running a backlog of ticks. */
            time_t elapsed = now.tv_sec - next.tv_sec - (now.tv_nsec < next.tv_nsec ? 1 : 0);
            next.tv_sec += (elapsed / period + 1) * period;
        } else if (!connected && resident_tick == NULL) {
            next = now;
            next.tv_sec += CONNECT_RETRY_SECONDS;
        }
        if (!wait_maintenance(next, &stop_signals)) {
            perror("worker maintenance wait");
            return 1;
        }
    }
    return 0;
}

static int run_maintenance_worker(const vr_config *config, const char *label, time_t period,
                                  int (*run_tick)(vr_db_pool *, bool)) {
    return run_resident_worker(config, label, period, 1U, run_tick, NULL, NULL, NULL);
}

static void run_historical_p2_resident_tick(vr_db_pool *database, const vr_config *config,
                                            void *context) {
    (void)context;
    vr_error error = {0};
    bool processed = false;
    if (!vr_historical_p2_render_tick_resident(database, config->storage_root,
            config->ffmpeg_binary, config->ffprobe_binary, &maintenance_stopping, &processed, &error)) {
        (void)fprintf(stderr, "historical P2 worker tick: %s\n", error.message);
    } else if (processed) {
        (void)puts("historical P2 operation processed: yes");
        (void)fflush(stdout);
    }
}
#endif

/* Unlike fixed-period maintenance, a completed attempt drains immediately.
 * Retry only connection setup, never a failed or ambiguous transaction. */
static int download_local_worker(bool pool) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error={0};
    const char *enabled=getenv("VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_WORKER");
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if (!enabled || strcmp(enabled,"true") || !vr_config_load(&config,&error) ||
        config.remote_renderer_enabled || config.worker_gateway ||
        (backend && !strcmp(backend,"index-echo")) || !config.ffprobe_binary ||
        config.ffprobe_binary[0]!='/' || access(config.ffprobe_binary,X_OK)!=0) {
        (void)fprintf(stderr,"ordinary local worker: disabled or unsupported configuration\n");
        return 2;
    }
    if (pool) return vr_download_local_pool_main(config.worker_count);
    sigset_t signals;
    if (!worker_signals(&signals)) {perror("ordinary local worker signals");return 1;}
    while (!maintenance_stopping) {
        vr_db_pool *database=NULL;
        bool processed=false;
        unsigned int delay=config.worker_poll_seconds;
        if (!vr_db_pool_open(config.database_url,1U,10U,&database,&error)) {
            (void)fprintf(stderr,"ordinary local worker: database setup failed (%d)\n",error.code);
            delay=5U;
        } else {
            bool okay=vr_download_local_tick(database,&config,&maintenance_stopping,&processed,&error);
            vr_db_pool_close(database);
            if (!okay) {
                (void)fprintf(stderr,"ordinary local worker: tick failed (%d); reconcile before restart\n",error.code);
                return 1;
            }
        }
        if (processed || maintenance_stopping) continue;
        struct timespec next;
        if (clock_gettime(CLOCK_MONOTONIC,&next)!=0) {perror("ordinary local worker clock");return 1;}
        next.tv_sec+=delay;
        if (!wait_maintenance(next,&signals)) {perror("ordinary local worker wait");return 1;}
    }
    return 0;
#else
    (void)pool;
    (void)fprintf(stderr,"ordinary local downloads require a build with backend libraries\n");
    return 2;
#endif
}

/* Rust P2 and subtitle timers use the default burst policy. A
 * failed pass is not a timer miss: stop for reconciliation, never retry
 * an unconfirmed COMMIT on the next slot. */
static int bili_reconcile(const char *command) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    const bool subtitles = strstr(command, "-subtitle-") != NULL;
    int (*tick)(const volatile sig_atomic_t *) = subtitles ? vr_bili_subtitle_reconcile_tick : vr_bili_p2_reconcile_tick;
    if (!strstr(command, "-worker")) return tick(NULL);
    sigset_t signals;
    struct timespec next;
    if (!worker_signals(&signals) || clock_gettime(CLOCK_MONOTONIC, &next) != 0) {
        perror(command);
        return 1;
    }
    while (!maintenance_stopping) {
        int rc = tick(&maintenance_stopping);
        if (rc != 0) return rc;
        next.tv_sec += subtitles ? 45 : 15;
        if (!wait_maintenance(next, &signals)) {
            perror(command);
            return 1;
        }
    }
    return 0;
#else
    (void)fprintf(stderr, "%s requires a build with backend libraries\n", command);
    return 2;
#endif
}

static int historical_p2_worker(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error = {0};
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "historical P2 worker setup: %s\n", error.message);
        return 2;
    }
    return run_resident_worker(&config, "historical P2 worker", 10, 2U, NULL,
                               run_historical_p2_resident_tick, NULL, NULL);
#else
    (void)fprintf(stderr, "historical-p2-worker requires a build with backend libraries\n");
    return 2;
#endif
}

#ifdef VR_HAVE_BACKEND_LIBRARIES
static int run_storage_retention(vr_db_pool *db, const vr_config *config, bool resident) {
    vr_retention_stats stats = {0};
    vr_error error = {0};
    if (!vr_storage_retention_tick(db, config->cleanup_grace_seconds,
                                   resident ? &maintenance_stopping : NULL, &stats, &error)) {
        (void)fprintf(stderr, "storage retention: %s\n", error.message);
        return 1;
    }
    if (!resident || stats.terminal || stats.published || stats.deferred) {
        (void)printf("storage_retention terminal=%zu published=%zu deferred=%zu\n",
                     stats.terminal, stats.published, stats.deferred);
        (void)fflush(stdout);
    }
    return 0;
}

static void retention_resident_tick(vr_db_pool *db, const vr_config *config, void *context) {
    (void)context;
    (void)run_storage_retention(db, config, true);
}
#endif

#ifdef VR_HAVE_BACKEND_LIBRARIES
static void terminal_scan_resident_tick(vr_db_pool *db, const vr_config *config, void *context) {
    (void)context;
    (void)vr_terminal_scan_tick(db, config, &maintenance_stopping);
}

typedef struct {
    bool summary;
    char after[37];
    int status;
} task_maintenance;

static void task_maintenance_tick(vr_db_pool *db, const vr_config *config, void *context) {
    task_maintenance *state = context;
    vr_error error = {0};
    bool ok = state->summary ? vr_task_summary_tick(db, config->storage_root, state->after, &error)
                             : vr_task_reconcile_tick(db, state->after, &error);
    if (!ok) fprintf(stderr, "task maintenance tick: %s\n", error.message);
    state->status = ok ? 0 : 1;
}

static int task_maintenance_run(bool summary, bool resident) {
    vr_config config;
    vr_error error = {0};
    vr_db_pool *db = NULL;
    task_maintenance state = {.summary = summary};
    if (summary && setpriority(PRIO_PROCESS, 0, 15) != 0) perror("summary worker priority");
    if (!vr_config_load(&config, &error)) {
        fprintf(stderr, "task maintenance config: %s\n", error.message);
        return 2;
    }
    /* Both workers retain the shortlist result (one connection) while writing. */
    const size_t connections = 2U;
    if (resident) return run_resident_worker(&config, summary ? "task summary" : "publish reconcile",
                                             summary ? 5 : 15, connections, NULL, task_maintenance_tick, &state, NULL);
    if (!vr_db_pool_open(config.database_url, connections, 10U, &db, &error)) {
        fprintf(stderr, "task maintenance database: %s\n", error.message);
        return 1;
    }
    task_maintenance_tick(db, &config, &state);
    vr_db_pool_close(db);
    return state.status;
}
#endif

static int terminal_scan(bool resident) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    if (!vr_terminal_scan_enabled()) {
        (void)printf("scheduled terminal cleanup disabled\n");
        return 0;
    }
    vr_config config;
    vr_error error = {0};
    vr_db_pool *db = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "terminal scan setup: %s\n", error.message);
        return 2;
    }
    if (resident) return run_resident_worker(&config, "terminal scan", 15, 1U, NULL,
                                             terminal_scan_resident_tick, NULL, NULL);
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &db, &error)) {
        (void)fprintf(stderr, "terminal scan setup: %s\n", error.message);
        return 1;
    }
    int status = vr_terminal_scan_tick(db, &config, NULL);
    vr_db_pool_close(db);
    return status;
#else
    (void)resident;
    (void)fprintf(stderr, "terminal scan requires a build with backend libraries\n");
    return 2;
#endif
}

static int storage_retention(bool resident) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error = {0};
    vr_db_pool *db = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "storage retention setup: %s\n", error.message);
        return 2;
    }
    if (resident) return run_resident_worker(&config, "storage retention", 300, 1U, NULL,
                                             retention_resident_tick, NULL, NULL);
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &db, &error)) {
        (void)fprintf(stderr, "storage retention setup: %s\n", error.message);
        return 1;
    }
    int status = run_storage_retention(db, &config, false);
    vr_db_pool_close(db);
    return status;
#else
    (void)resident;
    (void)fprintf(stderr, "storage retention requires a build with backend libraries\n");
    return 2;
#endif
}

static int worker_maintenance(bool resident, bool login_gc, bool reboot_recovery) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    const char *label = login_gc ? "authentication bucket maintenance" : "worker maintenance";
    int (*run_tick)(vr_db_pool *, bool) = login_gc ? run_login_limit_gc : run_maintenance_stages;
    vr_config config;
    vr_error error = {0};
    vr_db_pool *database = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "%s setup: %s\n", label, error.message);
        return resident ? 2 : 1;
    }
    if (resident) {
        int (*run_startup)(vr_db_pool *) = NULL;
        if (reboot_recovery) {
            if (vr_worker_reboot_topology_local(config.remote_renderer_enabled, config.worker_gateway)) {
                run_startup = run_reboot_recovery;
            } else {
                (void)printf("previous-boot recovery skipped: remote worker topology\n");
                (void)fflush(stdout);
            }
        }
        return run_resident_worker(&config, label, login_gc ? 300 : 60, 1U,
                                   run_tick, NULL, NULL, run_startup);
    }
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "%s setup: %s\n", label, error.message);
        return 1;
    }
    int status = run_tick(database, false);
    vr_db_pool_close(database);
    return status;
#else
    (void)fprintf(stderr, "%s requires a build with backend libraries\n",
                  reboot_recovery ? "worker-maintenance-with-reboot-recovery"
                  : login_gc ? (resident ? "auth-login-limit-gc" : "auth-login-limit-gc-tick")
                             : (resident ? "worker-maintenance" : "worker-maintenance-tick"));
    return 2;
#endif
}

static int publish_outbox(bool resident, bool batch) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    const char *label = batch ? "publish batch finished" : "publish cleanup";
    int (*run_tick)(vr_db_pool *, bool) = batch ? run_publish_batch_finished : run_publish_cleanup;
    if (!vr_outbox_publish_native_only()) {
        (void)fprintf(stderr, "%s requires native-only outbox mode\n", label);
        return 2;
    }
    if (!batch && !vr_outbox_publish_cleanup_enabled()) {
        (void)fprintf(stderr, "%s requires VIDEOROLL_V2_C_PUBLISH_CLEANUP=true\n", label);
        return 2;
    }
    vr_config config;
    vr_error error = {0};
    vr_db_pool *database = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "%s setup: %s\n", label, error.message);
        return 2;
    }
    if (resident) return run_maintenance_worker(&config, label, 5, run_tick);
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &database, &error)) {
        (void)fprintf(stderr, "%s setup: %s\n", label, error.message);
        return 1;
    }
    int status = run_tick(database, false);
    vr_db_pool_close(database);
    return status;
#else
    (void)fprintf(stderr, "%s requires a build with backend libraries\n",
                  batch ? (resident ? "publish-batch-finished-worker" : "publish-batch-finished-tick")
                        : (resident ? "publish-cleanup-worker" : "publish-cleanup-tick"));
    return 2;
#endif
}

#ifdef VR_HAVE_BACKEND_LIBRARIES
typedef struct {
    int64_t hours;
    vr_publish_timeout_cursor cursor;
} publish_timeout_state;

static int run_publish_timeout(vr_db_pool *pool, const vr_config *config,
                               publish_timeout_state *state, bool resident) {
    vr_publish_timeout_stats stats;
    vr_error error = {0};
    bool complete = vr_publish_timeout_tick(pool, config->database_url, state->hours,
        &state->cursor, &stats, resident ? &maintenance_stopping : NULL, &error);
    if (!resident || stats.scanned || stats.gate_busy) {
        (void)printf("publish timeout: scanned=%zu recovered=%zu deferred=%zu errors=%zu gate_busy=%s\n",
                     stats.scanned, stats.recovered, stats.deferred, stats.errors,
                     stats.gate_busy ? "true" : "false");
        if (resident) (void)fflush(stdout);
    }
    if (!complete) (void)fprintf(stderr, "publish timeout scan incomplete: %s\n", error.message);
    if (stats.errors) (void)fprintf(stderr, "publish timeout task transactions unconfirmed: %zu\n",
                                    stats.errors);
    return complete && stats.errors == 0U ? 0 : 1;
}

static void run_publish_timeout_resident_tick(vr_db_pool *pool, const vr_config *config,
                                              void *context) {
    (void)run_publish_timeout(pool, config, context, true);
}
#endif

static int publish_timeout(bool resident) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error = {0};
    vr_db_pool *pool = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "publish timeout setup: %s\n", error.message);
        return 2;
    }
    publish_timeout_state state = {.hours = vr_publish_timeout_hours()};
    if (resident) return run_resident_worker(&config, "publish timeout", 60, 1U, NULL,
                                             run_publish_timeout_resident_tick, &state, NULL);
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &pool, &error)) {
        (void)fprintf(stderr, "publish timeout setup: %s\n", error.message);
        return 1;
    }
    int status = run_publish_timeout(pool, &config, &state, false);
    vr_db_pool_close(pool);
    return status;
#else
    (void)fprintf(stderr, "%s requires a build with backend libraries\n",
                  resident ? "publish-timeout-worker" : "publish-timeout-tick");
    return 2;
#endif
}

#ifdef VR_HAVE_BACKEND_LIBRARIES
static int social_reconcile_tick(vr_db_pool *pool, vr_config *config, bool resident) {
    /* Each CLI pass owns a fresh single-connection pool. */
    vr_db_result *limits = NULL;
    vr_error error = {0};
    bool ok = vr_db_query_params(pool,
        "SELECT set_config('lock_timeout','3s',false),set_config('statement_timeout','10s',false)",
        0, NULL, &limits, &error);
    vr_db_result_free(limits);
    if (!ok) {
        (void)fprintf(stderr, "social reconciliation timeouts: %s\n", error.message);
        return 1;
    }
    int status = vr_social_reconcile_tick(pool, resident ? &maintenance_stopping : NULL);
    const char *handoff = getenv("VIDEOROLL_C_SAU_HANDOFF");
    if (!status && (!resident || !maintenance_stopping) && handoff && !strcmp(handoff,"true")) {
        vr_social_handoff_result result = vr_social_handoff_tick(pool, config,
            vr_social_publish_post_once, config);
        if (result == VR_HANDOFF_UNRESOLVED || result == VR_HANDOFF_STALE) {
            (void)fprintf(stderr,"SAU handoff outcome unresolved; verify before retry\n");
            return 1;
        }
    }
    return status;
}

static void social_reconcile_resident(vr_db_pool *pool, const vr_config *config, void *context) {
    (void)config;
    (void)social_reconcile_tick(pool, context, true);
}
#endif

static int social_reconcile(bool resident) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error = {0};
    vr_db_pool *pool = NULL;
    if (!vr_config_load(&config, &error)) {
        (void)fprintf(stderr, "social reconciliation setup: %s\n", error.message);
        return 2;
    }
    if (!config.social_publish_allowed) {
        (void)fprintf(stderr, "social reconciliation requires VIDEOROLL_V2_ENABLE_SAU_PUBLISH=true\n");
        return 2;
    }
    const char *handoff = getenv("VIDEOROLL_C_SAU_HANDOFF");
    if (handoff && !strcmp(handoff,"true") && !vr_social_handoff_configured(&config)) {
        (void)fprintf(stderr,"SAU handoff requires an authenticated loopback sidecar and identical shared media roots\n");
        return 2;
    }
    if (resident) return run_resident_worker(&config,"social reconciliation",15,1U,
        NULL,social_reconcile_resident,&config,NULL);
    if (!vr_db_pool_open(config.database_url, 1U, 10U, &pool, &error)) {
        (void)fprintf(stderr, "social reconciliation setup: %s\n", error.message);
        return 1;
    }
    int status = social_reconcile_tick(pool, &config, false);
    vr_db_pool_close(pool);
    return status;
#else
    (void)fprintf(stderr, "%s requires a build with backend libraries\n",
                  resident ? "social-reconcile-worker" : "social-reconcile-tick");
    return 2;
#endif
}

/* Explicit one-shot command, independent of the resident role lifecycle. */
static int worker_reboot_recovery_tick(void) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database=NULL;
    if (!vr_config_load(&config,&error)) {
        (void)fprintf(stderr,"worker previous-boot recovery setup: %s\n",error.message);
        return 1;
    }
    if (!vr_worker_reboot_topology_local(config.remote_renderer_enabled,config.worker_gateway)) {
        (void)printf("previous-boot recovery skipped: remote worker topology\n");
        return 0;
    }
    if (!vr_db_pool_open(config.database_url,1U,10U,&database,&error)) {
        (void)fprintf(stderr,"worker previous-boot recovery setup: %s\n",error.message);
        return 1;
    }
    int status=run_reboot_recovery(database);
    vr_db_pool_close(database);
    return status;
#else
    (void)fprintf(stderr,"worker-reboot-recovery-tick requires a build with backend libraries\n");
    return 2;
#endif
}

static int recover_failed_media(const char *job_id,bool dubbing) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    vr_config config;
    vr_error error;
    vr_db_pool *database=NULL;
    if (!vr_config_load(&config,&error) ||
        !vr_db_pool_open(config.database_url,1U,10U,&database,&error)) {
        (void)fprintf(stderr,"failed %s recovery setup: %s\n",dubbing?"dubbing":"subtitle",error.message);
        return 1;
    }
    bool okay=dubbing?vr_worker_recover_failed_dubbing(database,config.storage_root,job_id,&error):
        vr_worker_recover_failed_subtitle(database,config.storage_root,job_id,&error);
    vr_db_pool_close(database);
    if (!okay) {
        (void)fprintf(stderr,"failed %s recovery: %s\n",dubbing?"dubbing":"subtitle",error.message);
        return 1;
    }
    (void)printf("%s checkpoint recovery admitted\n",dubbing?"dubbing":"subtitle");
    return 0;
#else
    (void)job_id;
    (void)fprintf(stderr,"recover-failed-%s requires a build with backend libraries\n",dubbing?"dubbing":"subtitle");
    return 2;
#endif
}

static int outbox_audit(bool require_ready) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    const char *database_url = getenv("DATABASE_URL");
    if (!database_url || !*database_url) {
        (void)fprintf(stderr, "outbox audit: DATABASE_URL is required\n");
        return 1;
    }
    vr_db_pool *db = NULL;
    vr_error error;
    if (!vr_db_pool_open(database_url, 1U, 10U, &db, &error)) {
        (void)fprintf(stderr, "outbox audit: %s\n", error.message);
        return 1;
    }
    char *report = NULL;
    bool ready = false;
    const bool audited = vr_outbox_audit(db, &report, &ready, &error);
    vr_db_pool_close(db);
    if (!audited) {
        (void)fprintf(stderr, "outbox audit: %s\n", error.message);
        return 1;
    }
    const bool printed = puts(report) != EOF && fflush(stdout) == 0;
    free(report);
    if (!printed) {
        (void)fprintf(stderr, "outbox audit: unable to write report\n");
        return 1;
    }
    if (require_ready && !ready) {
        (void)fprintf(stderr, "Error: unresolved outbox delivery rows block cutover\n");
        return 1;
    }
    return 0;
#else
    (void)require_ready;
    (void)fprintf(stderr, "outbox-audit requires a build with backend libraries\n");
    return 2;
#endif
}

int main(int argc, char **argv) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
    /* Fixed self-exec resolver, no configuration or database initialization. */
    if (argc == 5 && strcmp(argv[1], "internal-catalog-resolve") == 0)
        return vr_catalog_dns_child(argv[2],argv[3],argv[4]);
    if (argc==4 && !strcmp(argv[1],"dubbing-tick")) {
        vr_config config;
        vr_error error={0};
        vr_db_pool *db=NULL;
        bool handed_off=false;
        bool okay=vr_config_load(&config,&error)&&vr_db_pool_open(config.database_url,1U,10U,&db,&error)&&
            vr_dubbing_tick(db,&config,argv[2],argv[3],&handed_off,&error);
        if (db) vr_db_pool_close(db);
        if (!okay) {fprintf(stderr,"dubbing-tick: %s\n",error.message);return 1;}
        puts(handed_off?"handed-off":"idle");
        return 0;
    }
    if ((argc==2 || argc==4) && (!strcmp(argv[1],"render-dispatch-tick")||!strcmp(argv[1],"render-local-tick"))) {
        vr_config config;
        vr_error error={0};
        vr_db_pool *db=NULL;
        bool remote=!strcmp(argv[1],"render-dispatch-tick"),completed=false;
        bool okay=vr_config_load(&config,&error)&&vr_db_pool_open(config.database_url,1U,10U,&db,&error)&&
            (remote?vr_render_dispatch_tick:vr_render_local_tick)(db,&config,argc==4?argv[2]:NULL,
                argc==4?argv[3]:NULL,&completed,&error);
        if (db) vr_db_pool_close(db);
        if (!okay) {fprintf(stderr,"%s: %s\n",argv[1],error.message);return 1;}
        puts(completed?(remote?"dispatched":"rendered"):"idle");
        return 0;
    }
    if ((argc==4 || (argc==5 && !strcmp(argv[4],"--overlay-band"))) && !strcmp(argv[1],"render-ass")) {
        vr_config config;
        vr_error error={0};
        vr_db_pool *db=NULL;
        char *script=NULL;
        size_t length=0;
        bool okay=vr_config_load(&config,&error) && vr_db_pool_open(config.database_url,1U,10U,&db,&error) &&
            vr_render_snapshot_ass(db,&config,argv[2],argv[3],argc==5,&script,&length,&error);
        if (db) vr_db_pool_close(db);
        if (!okay) {fprintf(stderr,"render-ass: %s\n",error.message);return 1;}
        okay=fwrite(script,1,length,stdout)==length && fflush(stdout)==0;
        free(script);
        return okay ? 0 : 1;
    }
    if (argc==4 && (!strcmp(argv[1],"subtitle-snapshot-tick") || !strcmp(argv[1],"subtitle-tick"))) {
        vr_config config;
        vr_error error={0};
        vr_db_pool *db=NULL;
        bool settled=false;
        if (!vr_config_load(&config,&error)) {
            fprintf(stderr,"subtitle recovery configuration: %s\n",error.message);
            return 2;
        }
        if (config.remote_renderer_enabled || config.worker_gateway) {
            fprintf(stderr,"subtitle recovery requires local execution\n");
            return 2;
        }
        bool recover=!strcmp(argv[1],"subtitle-snapshot-tick");
        bool okay=vr_db_pool_open(config.database_url,1U,10U,&db,&error) && (recover ?
            vr_native_subtitle_snapshot_tick(db,config.storage_root,argv[2],argv[3],
                                             config.job_lease_seconds,&settled,&error) :
            vr_subtitle_external_tick(db,&config,argv[2],argv[3],&settled,&error));
        if (db) vr_db_pool_close(db);
        if (!okay) {fprintf(stderr,"%s: %s\n",argv[1],error.message);return 1;}
        puts(settled ? (recover ? "settled" : "worked") : "idle");
        return 0;
    }
#endif
    if (argc == 1 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(argv[0]);
        return 0;
    }
    if (strcmp(argv[1], "--version") == 0) {
        (void)printf("%s\n", VR_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "contract-audit") == 0) {
        bool json = false, require_verified = false;
        for (int i = 2; i < argc; ++i) {
            if (!json && !strcmp(argv[i], "--json")) json = true;
            else if (!require_verified && !strcmp(argv[i], "--require-verified")) require_verified = true;
            else {
                fprintf(stderr, "Usage: %s contract-audit [--json] [--require-verified]\n", argv[0]);
                return 2;
            }
        }
        return print_contract_audit(json, require_verified);
    }
    if (strcmp(argv[1], "standalone-preflight") == 0) {
        if (argc == 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h"))) {
            (void)printf("Usage: %s standalone-preflight [--startup]\n", argv[0]);
            return 0;
        }
        if (argc != 2 && !(argc == 3 && !strcmp(argv[2], "--startup"))) {
            (void)fprintf(stderr, "Usage: %s standalone-preflight [--startup]\n", argv[0]);
            return 2;
        }
#ifdef VR_HAVE_SQLX_MANIFEST
        return vr_standalone_preflight(argc == 3);
#else
        (void)fprintf(stderr, "standalone-preflight requires a full CMake build\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "outbox-adopt") == 0) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_outbox_adopt(argc, argv);
#else
        (void)fprintf(stderr, "outbox-adopt requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (!strcmp(argv[1], "task-ownership-bulk") || !strcmp(argv[1], "task-ownership-adopt")) {
#ifdef VR_HAVE_SQLX_MANIFEST
        return vr_task_ownership_main(argc, argv);
#else
        fputs("task ownership cutover requires a full CMake build\n", stderr);
        return 2;
#endif
    }
    if (strcmp(argv[1], "workflow-audit") == 0) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_workflow_audit_main(argc, argv);
#else
        (void)fprintf(stderr, "workflow-audit requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "task-ownership-audit") == 0) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_task_ownership_audit_main(argc, argv);
#else
        (void)fprintf(stderr, "task-ownership-audit requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "storage-integrity-audit") == 0) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_storage_integrity_audit(argc, argv);
#else
        (void)fprintf(stderr, "storage-integrity-audit requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "outbox-audit") == 0) {
        if (argc == 2) return outbox_audit(false);
        if (argc == 3 && strcmp(argv[2], "--require-ready") == 0) return outbox_audit(true);
        if (argc == 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h"))) {
            (void)printf("Usage: %s outbox-audit [--require-ready]\n", argv[0]);
            return 0;
        }
        (void)fprintf(stderr, "Usage: %s outbox-audit [--require-ready]\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "config-check") == 0 && argc == 2) {
        return config_check();
    }
    if (strcmp(argv[1], "api") == 0 && argc == 2) {
        return run_role("orchestrator_api");
    }
    if (strcmp(argv[1], "worker-group") == 0) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_worker_group_main(argc - 2, argv + 2);
#else
        (void)fprintf(stderr, "worker-group requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "bili-auto-append-tick") == 0 && argc == 2) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_bili_auto_append_main();
#else
        (void)fprintf(stderr, "bili-auto-append-tick requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "render-tick") == 0 && argc == 2) {
        return render_tick();
    }
    if (strcmp(argv[1], "render-receipt-worker") == 0 && argc == 2) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_run_render_receipt_worker();
#else
        (void)fprintf(stderr, "render-receipt-worker requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (argc == 2 && (!strcmp(argv[1], "bili-p2-reconcile-tick") || !strcmp(argv[1], "bili-p2-reconcile-worker") ||
                      !strcmp(argv[1], "bili-subtitle-reconcile-tick") || !strcmp(argv[1], "bili-subtitle-reconcile-worker"))) {
        return bili_reconcile(argv[1]);
    }
    if (strcmp(argv[1], "historical-p2-reconcile-tick") == 0 && argc == 2) {
        return historical_p2_reconcile_tick();
    }
    if (strcmp(argv[1], "historical-p2-tick") == 0 && argc == 2) {
        return historical_p2_tick();
    }
    if (strcmp(argv[1], "historical-p2-worker") == 0 && argc == 2) {
        return historical_p2_worker();
    }
    if (strcmp(argv[1], "download-reuse") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], false, false, false, false);
    }
    if (strcmp(argv[1], "download-ordinary-reuse") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], false, false, false, true);
    }
    if (strcmp(argv[1], "recover-failed-subtitle") == 0 && argc == 3) {
        return recover_failed_media(argv[2],false);
    }
    if (strcmp(argv[1], "recover-failed-dubbing") == 0 && argc == 3) {
        return recover_failed_media(argv[2],true);
    }
    if (strcmp(argv[1], "worker-reboot-recovery-tick") == 0 && argc == 2) {
        return worker_reboot_recovery_tick();
    }
    if (argc == 2 && (!strcmp(argv[1], "terminal-cleanup-worker") || !strcmp(argv[1], "terminal-cleanup-tick"))) {
        return terminal_scan(!strcmp(argv[1], "terminal-cleanup-worker"));
    }
    if (argc == 2 && (!strcmp(argv[1], "storage-retention-worker") || !strcmp(argv[1], "storage-retention-tick"))) {
        return storage_retention(!strcmp(argv[1], "storage-retention-worker"));
    }
    if (strcmp(argv[1], "worker-maintenance-tick") == 0 && argc == 2) {
        return worker_maintenance(false, false, false);
    }
    if (strcmp(argv[1], "worker-maintenance") == 0 && argc == 2) {
        return worker_maintenance(true, false, false);
    }
    if (strcmp(argv[1], "worker-maintenance-with-reboot-recovery") == 0 && argc == 2) {
        /* Only a supervisor that has drained and excluded the Rust Worker
         * and legacy maintenance may select this combined worker role. */
        return worker_maintenance(true, false, true);
    }
    if (strcmp(argv[1], "auth-login-limit-gc-tick") == 0 && argc == 2) {
        return worker_maintenance(false, true, false);
    }
    if (strcmp(argv[1], "auth-login-limit-gc") == 0 && argc == 2) {
        return worker_maintenance(true, true, false);
    }
    if (argc == 2 && (!strcmp(argv[1], "abandoned-upload-gc") || !strcmp(argv[1], "abandoned-upload-gc-tick"))) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_abandoned_upload_gc_main(!strcmp(argv[1], "abandoned-upload-gc-tick"));
#else
        (void)fprintf(stderr, "%s requires a build with backend libraries\n", argv[1]);
        return 2;
#endif
    }
#ifdef VR_HAVE_BACKEND_LIBRARIES
    if (argc == 2 && (!strcmp(argv[1], "task-summary-worker") || !strcmp(argv[1], "task-summary-tick") ||
                      !strcmp(argv[1], "publish-reconcile-worker") || !strcmp(argv[1], "publish-reconcile-tick"))) {
        return task_maintenance_run(argv[1][0] == 't', strstr(argv[1], "-worker") != NULL);
    }
#endif
    if (argc == 2 && (!strcmp(argv[1], "publish-cleanup-worker") || !strcmp(argv[1], "publish-cleanup-tick"))) {
        return publish_outbox(!strcmp(argv[1], "publish-cleanup-worker"), false);
    }
    if (argc == 2 && (!strcmp(argv[1], "publish-batch-finished-worker") ||
                      !strcmp(argv[1], "publish-batch-finished-tick"))) {
        return publish_outbox(!strcmp(argv[1], "publish-batch-finished-worker"), true);
    }
    if (argc == 2 && (!strcmp(argv[1], "publish-timeout-worker") || !strcmp(argv[1], "publish-timeout-tick"))) {
        return publish_timeout(!strcmp(argv[1], "publish-timeout-worker"));
    }
    if (argc == 2 && (!strcmp(argv[1], "social-reconcile-worker") || !strcmp(argv[1], "social-reconcile-tick"))) {
        return social_reconcile(!strcmp(argv[1], "social-reconcile-worker"));
    }
#ifdef VR_HAVE_BACKEND_LIBRARIES
    if (argc == 2 && (!strcmp(argv[1], "sau-native-worker") || !strcmp(argv[1], "sau-native-tick"))) {
        return vr_sau_native_worker_main(!strcmp(argv[1], "sau-native-worker"));
    }
    if (argc == 2 && (!strcmp(argv[1], "sau-check-worker") || !strcmp(argv[1], "sau-check-tick"))) {
        return vr_sau_check_worker_main(!strcmp(argv[1], "sau-check-worker"));
    }
#endif
    if (argc == 2 && (!strcmp(argv[1], "source-tick") || !strcmp(argv[1], "youtube-subscription-worker"))) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_youtube_subscription_worker_main(!strcmp(argv[1], "source-tick"));
#else
        (void)fprintf(stderr, "%s requires a build with backend libraries\n", argv[1]);
        return 2;
#endif
    }
    if (argc == 2 && (!strcmp(argv[1], "youtube-home-worker") || !strcmp(argv[1], "scan-youtube-home-due"))) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_youtube_home_worker_main(!strcmp(argv[1], "scan-youtube-home-due"));
#else
        (void)fprintf(stderr, "%s requires a build with backend libraries\n", argv[1]);
        return 2;
#endif
    }
    if (argc == 2 && (!strcmp(argv[1], "download-ordinary-local-worker") ||
                      !strcmp(argv[1], "download-ordinary-local-pool"))) {
        return download_local_worker(!strcmp(argv[1], "download-ordinary-local-pool"));
    }
    if (strcmp(argv[1], "download-ordinary-tick") == 0 && argc == 2) {
        return download_ordinary_tick();
    }
    if (argc == 2 && (!strcmp(argv[1], "download-worker") || !strcmp(argv[1], "subtitle-worker") ||
                      !strcmp(argv[1], "render-worker") || !strcmp(argv[1], "dubbing-worker"))) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_media_worker_main(!strcmp(argv[1], "dubbing-worker") ? VR_MEDIA_DUBBING :
                                    !strcmp(argv[1], "render-worker") ? VR_MEDIA_RENDER :
                                    !strcmp(argv[1], "subtitle-worker") ? VR_MEDIA_SUBTITLE : VR_MEDIA_DOWNLOAD);
#else
        (void)fprintf(stderr, "%s requires a build with backend libraries\n", argv[1]);
        return 2;
#endif
    }
    if (strcmp(argv[1], "download-manual-enqueued-reuse") == 0 && argc == 4) {
        return download_manual_enqueued_reuse(argv[2],argv[3]);
    }
    if (argc == 2 && (!strcmp(argv[1], "publish-worker") || !strcmp(argv[1], "outbox-worker"))) {
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_background_worker_main(!strcmp(argv[1], "outbox-worker"));
#else
        (void)fprintf(stderr, "%s requires a build with backend libraries\n", argv[1]);
        return 2;
#endif
    }
    if (!strcmp(argv[1], "publish-batch-settle")) {
        if (argc != 4) {
            (void)fprintf(stderr, "usage: publish-batch-settle TASK_ID BATCH_ID\n");
            return 2;
        }
#ifdef VR_HAVE_BACKEND_LIBRARIES
        return vr_publish_batch_settle_main(argv[2],argv[3]);
#else
        (void)fprintf(stderr, "publish-batch-settle requires a build with backend libraries\n");
        return 2;
#endif
    }
    if (strcmp(argv[1], "download-ordinary-run") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], false, false, true, true);
    }
    if (strcmp(argv[1], "download-recovery-checkpoint") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], true, false, false, false);
    }
    if (strcmp(argv[1], "download-recovery-tick") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], true, true, false, false);
    }
    if (strcmp(argv[1], "download-recovery-run") == 0 && argc == 4) {
        return download_reuse(argv[2], argv[3], true, true, true, false);
    }
    if (strcmp(argv[1], "service") == 0 && argc == 3) {
        const char *role = service_name(argv[2]);
        if (role == NULL) {
            (void)fprintf(stderr, "unsupported service role: %s\n", argv[2]);
            return 2;
        }
        return run_role(role);
    }
    if (strcmp(argv[1], "contract-route") == 0 && argc == 4) {
        const vr_route_contract *route = vr_legacy_route_find(argv[2], argv[3]);
        if (route == NULL) {
            (void)fprintf(stderr, "no legacy contract for %s %s\n", argv[2], argv[3]);
            return 2;
        }
        (void)printf("service=%s method=%s path=%s handler=%s response_model=%s c_status=%s contract_status=%s service_adapter=%s\n",
                     route->service,
                     route->method,
                     route->path,
                     route->handler,
                     route->response_model == NULL ? "-" : route->response_model,
                     route->c_migration_status,
                     route->contract_status,
                     route->service_native_adapter ? "true" : "false");
        return 0;
    }

    (void)fprintf(stderr, "unknown command or invalid arguments\n");
    print_usage(argv[0]);
    return 2;
}
