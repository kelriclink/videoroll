#include "videoroll/outbox_dispatch_native.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *url = getenv("FIXTURE_DB"), *marker = getenv("FIXTURE_MARKER");
    vr_db_pool *db = NULL;
    vr_db_result *r = NULL;
    vr_error error = {0};
    const bool stopped = argc == 2 && strcmp(argv[1], "stop") == 0;
    const bool twice = argc == 2 && strcmp(argv[1], "twice") == 0;
    volatile sig_atomic_t stopping = 1;
    int rc = 1;
    if (argc > 2 || (argc == 2 && !twice && !stopped) || !url || !marker ||
        !strstr(url, "@localhost/postgres?host=%2Ftmp%2Fvr-outbox-dispatch-") ||
        !vr_db_pool_open(url, 1, 2, &db, &error)) return 1;
    if (!vr_db_query_params(db,
            "SELECT 1 FROM vr_outbox_dispatch_fixture WHERE marker=$1 AND current_database()='postgres'"
            " AND inet_server_addr() IS NULL", 1, &marker, &r, &error) ||
        vr_db_result_rows(r) != 1) goto done;
    vr_db_result_free(r);
    r = NULL;
    for (int i = 0; i < (twice ? 2 : 1); ++i) {
        bool worked = true;
        bool ok = stopped ? vr_outbox_dispatch_native_tick_until_stopped(db, &stopping, &worked, &error)
                          : vr_outbox_dispatch_native_tick(db, &worked, &error);
        if (ok) {
            puts(worked ? "ack" : "idle");
        } else if (!worked && error.code == VR_ERROR_CONFLICT) {
            puts("blocked");
        } else if (error.code == VR_ERROR_INTERNAL) {
            puts(worked ? "error+ack" : "error");
        } else goto done;
    }
    rc = 0;
done:
    vr_db_result_free(r);
    vr_db_pool_close(db);
    return rc;
}
