/* Disposable PostgreSQL only. The deferred trigger terminates its own session. */
#include "videoroll/db.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void command(vr_db_transaction *tx, const char *sql) {
    vr_db_result *r = NULL;
    vr_error e;
    assert(vr_db_transaction_query(tx, sql, 0, NULL, &r, &e));
    vr_db_result_free(r);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    vr_db_pool *pool = NULL;
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    vr_error e;
    bool unknown = true;
    assert(vr_db_pool_open(argv[1], 1, 1, &pool, &e));
    assert(vr_db_transaction_begin(pool, &tx, &e));
    command(tx, "CREATE TEMP TABLE checked(n int UNIQUE DEFERRABLE INITIALLY DEFERRED)");
    assert(vr_db_transaction_commit_checked(tx, &unknown, &e) && !unknown);

    assert(vr_db_transaction_begin(pool, &tx, &e));
    command(tx, "INSERT INTO checked VALUES (1), (1)");
    unknown = true;
    assert(!vr_db_transaction_commit_checked(tx, &unknown, &e) && !unknown);
    assert(vr_db_transaction_begin(pool, &tx, &e));
    assert(!vr_db_transaction_query_prepared(tx, "SELECT 1/0", 0, NULL, &r, &e));
    unknown = true;
    assert(!vr_db_transaction_commit_checked(tx, &unknown, &e) && !unknown);

    assert(vr_db_transaction_begin(pool, &tx, &e));
    command(tx, "CREATE FUNCTION pg_temp.disconnect() RETURNS trigger LANGUAGE plpgsql AS "
                "$$ BEGIN PERFORM pg_terminate_backend(pg_backend_pid()); RETURN NEW; END $$");
    command(tx, "CREATE CONSTRAINT TRIGGER disconnect AFTER INSERT ON checked "
                "DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION pg_temp.disconnect()");
    command(tx, "INSERT INTO checked VALUES (2)");
    assert(!vr_db_transaction_commit_checked(tx, &unknown, &e) && unknown);
    assert(!vr_db_query_params(pool, "SELECT 1", 0, NULL, &r, &e));
    assert(!r && strstr(e.message, "no usable PostgreSQL connections remain"));
    vr_db_pool_close(pool);
    puts("PASS commit confirmation, deferred rejection, rollback tag and mid-commit disconnect");
    return 0;
}
