#include "videoroll/outbox_batch_finished.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool fixture_url(const char *url) {
    static const char start[] = "postgresql://postgres:";
    static const char path[] = "@localhost/postgres?host=%2Ftmp%2Fvr-batch-event-";
    if (!url || strncmp(url, start, sizeof(start) - 1U) != 0) return false;
    url += sizeof(start) - 1U;
    if (strspn(url, "0123456789abcdef") != 32U) return false;
    url += 32U;
    if (strncmp(url, path, sizeof(path) - 1U) != 0) return false;
    url += sizeof(path) - 1U;
    return strspn(url, "abcdefghijklmnopqrstuvwxyz0123456789_") == 8U && strcmp(url + 8U, "%2Fpg") == 0;
}

int main(int argc, char **argv) {
    const char *url = getenv("FIXTURE_DB"), *marker = getenv("FIXTURE_MARKER");
    vr_db_pool *pool = NULL;
    vr_db_result *r = NULL;
    vr_error error = {0};
    bool acknowledged = true;
    int rc = EXIT_FAILURE;
    if (argc != 2 || !fixture_url(url) || !marker || strlen(marker) != 32U ||
        !vr_db_pool_open(url, 1, 2, &pool, &error)) goto done;
    if (!vr_db_query_params(pool,
            "SELECT 1 FROM vr_batch_finished_fixture WHERE marker=$1 AND current_database()='postgres'"
            " AND inet_server_addr() IS NULL", 1, &marker, &r, &error) ||
        vr_db_result_rows(r) != 1U) goto done;
    vr_db_result_free(r);
    r = NULL;
    if (vr_outbox_batch_finished(pool, argv[1], &acknowledged, &error)) {
        puts(acknowledged ? "ack" : "skip");
    } else if (!acknowledged && error.code == VR_ERROR_CONFLICT) {
        puts("conflict");
    } else if (!acknowledged && error.code == VR_ERROR_INTERNAL &&
               strcmp(error.message, "unable to commit PostgreSQL transaction") == 0) {
        puts("commit-rollback");
    } else if (!acknowledged && error.code == VR_ERROR_LOCK_BUSY) {
        puts("busy");
    } else goto done;
    rc = EXIT_SUCCESS;
done:
    if (rc != EXIT_SUCCESS) fprintf(stderr, "batch finished fixture rejected: %s\n", error.message);
    vr_db_result_free(r);
    if (pool) vr_db_pool_close(pool);
    return rc;
}
