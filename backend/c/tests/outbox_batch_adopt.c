#define _POSIX_C_SOURCE 200809L
#include "videoroll/outbox_batch_adopt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Invoked only by outbox_batch_adopt_isolated.py inside its private namespace.
 * The URL and challenge belong to the freshly initialized local fixture. */
int main(void) {
    const char *url = getenv("FIXTURE_DB"), *marker = getenv("FIXTURE_MARKER");
    vr_db_pool *pool = NULL;
    vr_db_transaction *writer = NULL;
    vr_db_result *r = NULL;
    vr_error error = {0};
    unsigned long n = 99;
    int rc = 1;
    if (!url || !marker || !strstr(url, "@localhost/postgres?host=%2Ftmp%2Fvr-outbox-") ||
        !vr_db_pool_open(url, 2, 2, &pool, &error)) return 1;
    if (!vr_db_query_params(pool,
            "SELECT 1 FROM vr_outbox_fixture WHERE marker=$1 AND current_database()='postgres'"
            " AND inet_server_addr() IS NULL", 1, &marker, &r, &error) ||
        vr_db_result_rows(r) != 1) goto done;
    vr_db_result_free(r);
    r = NULL;
    if (getenv("TEST_LOCK")) {
        if (!vr_db_transaction_begin(pool, &writer, &error) ||
            !vr_db_transaction_query(writer, "LOCK TABLE outbox_events IN ROW EXCLUSIVE MODE",
                                     0, NULL, &r, &error)) goto done;
    }
    if (vr_outbox_batch_adopt(pool, getenv("QUIESCED") != NULL, &n, &error)) {
        printf("adopted:%lu\n", n);
    } else {
        if (n != 0) goto done;
        switch (error.code) {
        case VR_ERROR_LOCK_BUSY: puts("busy"); break;
        case VR_ERROR_CONFLICT: puts("blocked"); break;
        case VR_ERROR_INTERNAL: puts("rollback"); break;
        default: goto done;
        }
    }
    rc = 0;
done:
    vr_db_result_free(r);
    if (writer) vr_db_transaction_rollback(writer);
    vr_db_pool_close(pool);
    return rc;
}
