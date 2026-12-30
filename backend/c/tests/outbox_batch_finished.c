#include "videoroll/outbox_batch_finished.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *url = getenv("FIXTURE_DB"), *marker = getenv("FIXTURE_MARKER");
    vr_db_pool *pool = NULL;
    vr_db_result *r = NULL;
    vr_error error = {0};
    bool acknowledged = true;
    int rc = 1;
    if (argc != 2 || !url || !marker || !strstr(url, "@localhost/postgres?host=%2Ftmp%2Fvr-outbox-") ||
        !vr_db_pool_open(url, 1, 2, &pool, &error)) return 1;
    if (!vr_db_query_params(pool,
            "SELECT 1 FROM vr_outbox_fixture WHERE marker=$1 AND current_database()='postgres'"
            " AND inet_server_addr() IS NULL", 1, &marker, &r, &error) ||
        vr_db_result_rows(r) != 1) goto done;
    vr_db_result_free(r);
    r = NULL;
    if (vr_outbox_batch_finished(pool, argv[1], &acknowledged, &error)) {
        puts(acknowledged ? "ack" : "skip");
    } else if (!acknowledged && error.code == VR_ERROR_CONFLICT) {
        puts("blocked");
    } else if (!acknowledged && error.code == VR_ERROR_INTERNAL) {
        puts("rollback");
    } else goto done;
    rc = 0;
done:
    vr_db_result_free(r);
    vr_db_pool_close(pool);
    return rc;
}
