#include "videoroll/publish_timeout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool check_marker(vr_db_pool *pool, const char *marker, vr_error *error) {
    vr_db_result *result = NULL;
    bool ok = vr_db_query_params(pool,
        "SELECT EXISTS(SELECT 1 FROM vr_publish_timeout_fixture WHERE marker=$1::text)"
        " AND current_setting('server_version_num')::integer/10000=18"
        " AND inet_server_addr() IS NULL AND current_database()='postgres'",
        1, &marker, &result, error);
    const char *value = ok ? vr_db_result_value(result, 0, 0, NULL) : NULL;
    ok = value && strcmp(value, "t") == 0;
    vr_db_result_free(result);
    return ok;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "hours")) {
        printf("%lld\n", (long long)vr_publish_timeout_hours());
        return 0;
    }
    const char *socket = getenv("VR_PUBLISH_TIMEOUT_FIXTURE_SOCKET");
    const char *marker = getenv("VR_PUBLISH_TIMEOUT_FIXTURE_MARKER");
    const char prefix[] = "/tmp/vr-publish-timeout-test-";
    if (!socket || !marker || strncmp(socket, prefix, sizeof(prefix)-1U) ||
        strspn(socket, "/-_abcdefghijklmnopqrstuvwxyz0123456789") != strlen(socket) ||
        strstr(socket, "/../") || strlen(marker) != 32U) return 2;
    char dsn[256];
    int len = snprintf(dsn, sizeof(dsn), "host=%s port=5432 dbname=postgres user=postgres", socket);
    if (len < 0 || (size_t)len >= sizeof(dsn)) return 2;
    vr_error error = {0};
    vr_db_pool *pool = NULL;
    if (!vr_db_pool_open(dsn, 1U, 1U, &pool, &error)) goto failed;
    if (!check_marker(pool, marker, &error)) goto failed;
    if (argc == 3 && !strcmp(argv[1], "fence")) {
        vr_db_transaction *tx = NULL;
        bool blocked = false;
        if (!vr_db_transaction_begin(pool, &tx, &error)) goto failed;
        bool ok = vr_publish_timeout_publication_fence(tx, argv[2], &blocked, &error);
        if (!vr_db_transaction_rollback_checked(tx) || !ok) goto failed;
        puts(blocked ? "true" : "false");
    } else if (argc == 2 && (!strcmp(argv[1], "tick") || !strcmp(argv[1], "stopped"))) {
        vr_publish_timeout_cursor cursor = {0};
        vr_publish_timeout_stats stats;
        volatile sig_atomic_t stop = !strcmp(argv[1], "stopped");
        do {
            if (!vr_publish_timeout_tick(pool, dsn, vr_publish_timeout_hours(), &cursor, &stats, &stop, &error))
                goto failed;
            printf("%zu %zu %zu %zu %d\n", stats.scanned, stats.recovered, stats.deferred, stats.errors, stats.gate_busy);
            if (stats.gate_busy) break;
        } while (cursor.task_id[0]);
    } else goto failed;
    vr_db_pool_close(pool);
    return 0;
failed:
    fprintf(stderr, "publish timeout fixture failed (%d): %s\n", (int)error.code, error.message);
    vr_db_pool_close(pool);
    return 1;
}
