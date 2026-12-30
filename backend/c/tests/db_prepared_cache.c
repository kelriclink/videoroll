/* Run against a disposable PostgreSQL database, as for vr_db_commit_test. */
#include "videoroll/db.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char query[] = "SELECT coalesce($1::text, 'null')";
static const char executions[] =
    "SELECT sum(generic_plans + custom_plans)::text FROM pg_prepared_statements WHERE NOT from_sql";
static const char statements[] = "SELECT count(*) FROM pg_prepared_statements WHERE NOT from_sql";

static void check(vr_db_result *r, const char *expected) {
    if (expected) {
        assert(vr_db_result_rows(r) == 1U);
        const char *value = vr_db_result_value(r, 0, 0, NULL);
        assert(value && strcmp(value, expected) == 0);
    }
    vr_db_result_free(r);
}

static void plain(vr_db_pool *pool, const char *sql, const char *expected) {
    vr_db_result *r = NULL;
    vr_error error;
    assert(vr_db_query_params(pool, sql, 0, NULL, &r, &error));
    check(r, expected);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    vr_db_pool *pool = NULL;
    vr_db_result *r = NULL, *held = NULL;
    vr_db_transaction *tx = NULL;
    vr_error e;
    const char *args[] = {"one"};
    char copy[sizeof(query)];
    memcpy(copy, query, sizeof(query));
    assert(vr_db_pool_open(argv[1], 2, 1, &pool, &e));
    assert(vr_db_query_prepared(pool, copy, 1, args, &held, &e));
    copy[0] = 'X'; /* The key must not borrow caller memory. */
    plain(pool, statements, "0"); /* first lease still held */
    args[0] = NULL;
    assert(vr_db_query_prepared(pool, query, 1, args, &r, &e));
    check(r, "null");
    plain(pool, executions, "1");
    check(held, "one");
    args[0] = "two";
    assert(vr_db_transaction_begin_read_only(pool, &tx, &e));
    assert(vr_db_transaction_query_prepared(tx, query, 1, args, &r, &e));
    check(r, "two");
    assert(vr_db_transaction_commit(tx, &e));
    plain(pool, statements, "1");
    plain(pool, executions, "2");

    /* Missing statement and duplicate name must not poison the transaction. */
    plain(pool, "DEALLOCATE ALL", NULL);
    assert(vr_db_transaction_begin(pool, &tx, &e));
    assert(vr_db_transaction_query_prepared(tx, query, 1, args, &r, &e));
    check(r, "two");
    assert(vr_db_transaction_query(tx, "PREPARE vr_read_0 AS SELECT 99", 0, NULL, &r, &e));
    check(r, NULL);
    assert(vr_db_transaction_query_prepared(tx, query, 1, args, &r, &e));
    check(r, "two");
    assert(vr_db_transaction_commit(tx, &e));
    plain(pool, statements, "0");
    assert(vr_db_query_prepared(pool, query, 1, args, &r, &e));
    check(r, "two");
    plain(pool, statements, "1");

    /* A changed result type invalidates a prepared plan. */
    plain(pool, "CREATE TEMP TABLE cache_shape AS SELECT 42 AS n", NULL);
    const char shape[] = "SELECT * FROM cache_shape";
    assert(vr_db_query_prepared(pool, shape, 0, NULL, &r, &e));
    check(r, "42");
    plain(pool, "ALTER TABLE cache_shape ADD COLUMN extra text", NULL);
    assert(vr_db_query_prepared(pool, shape, 0, NULL, &r, &e));
    assert(vr_db_result_columns(r) == 2U);
    check(r, "42");
    vr_db_pool_close(pool);

    assert(vr_db_pool_open(argv[1], 1, 1, &pool, &e));
    plain(pool, statements, "0");
    char sql[16400];
    memset(sql, ' ', sizeof(sql));
    memcpy(sql, "SELECT 7", 8);
    sql[sizeof(sql) - 1] = '\0';
    assert(vr_db_query_prepared(pool, sql, 0, NULL, &r, &e));
    check(r, "7");
    plain(pool, statements, "0");
    for (int i = 0; i < 40; ++i) {
        snprintf(sql, sizeof(sql), "SELECT 7 /* %d */", i);
        assert(vr_db_query_prepared(pool, sql, 0, NULL, &r, &e));
        check(r, "7");
    }
    plain(pool, statements, "32");
    /* Returning a non-idle lease retires the physical connection. */
    plain(pool, "BEGIN", NULL);
    assert(!vr_db_query_prepared(pool, query, 1, args, &r, &e));
    assert(!r && strstr(e.message, "no usable PostgreSQL connections remain"));
    vr_db_pool_close(pool);
    assert(vr_db_pool_open(argv[1], 1, 1, &pool, &e));
    assert(vr_db_query_prepared(pool, "SELECT 7 /* 0 */", 0, NULL, &r, &e));
    check(r, "7");
    plain(pool, executions, "1");
    vr_db_pool_close(pool);
    puts("PASS per-session hits, transaction fallback, plan changes, limits and retirement");
    return 0;
}
