/* Link the real recovery functions, not libpq. Script only the DB boundary. */
#include "videoroll/download_runtime.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct vr_db_pool { int unused; };
struct vr_db_transaction { int unused; };
struct vr_db_result { const char *count; };
static vr_db_pool pool;
static vr_db_transaction tx;
static vr_db_result result;
static char calls[32];
static char fail_at;
static bool outstanding, print_sql;

static bool record(char step, vr_error *error) {
    assert(!outstanding && strlen(calls) < sizeof calls - 1);
    calls[strlen(calls)] = step;
    if (fail_at != step) return true;
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "fixture failure");
    return false;
}

bool vr_db_transaction_begin(vr_db_pool *p, vr_db_transaction **out, vr_error *error) {
    assert(p == &pool);
    if (!record('B', error)) return false;
    *out = &tx;
    return true;
}

bool vr_db_transaction_query(vr_db_transaction *t, const char *sql, int n,
                             const char *const values[], vr_db_result **out, vr_error *error) {
    assert(t == &tx && !n && !values);
    if (!strcmp(calls, "B")) {
        assert(!strcmp(sql, "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))"));
        if (!record('L', error)) return false;
    } else {
        assert(!strcmp(calls, "BL"));
        if (!record('Q', error)) return false;
        if (print_sql) puts(sql);
    }
    *out = &result;
    outstanding = true;
    return true;
}

void vr_db_result_free(vr_db_result *r) {
    if (!r) return;
    assert(r == &result && outstanding);
    outstanding = false;
}
size_t vr_db_result_rows(const vr_db_result *r) { assert(r == &result); return 1; }
size_t vr_db_result_columns(const vr_db_result *r) { assert(r == &result); return 1; }
bool vr_db_result_is_null(const vr_db_result *r, size_t i, size_t j) {
    assert(r == &result && !i && !j && outstanding);
    return !r->count;
}
const char *vr_db_result_value(const vr_db_result *r, size_t i, size_t j, size_t *len) {
    assert(r == &result && !i && !j && outstanding);
    *len = strlen(r->count);
    return r->count;
}
bool vr_db_transaction_commit(vr_db_transaction *t, vr_error *error) {
    assert(t == &tx);
    return record('C', error);
}
void vr_db_transaction_rollback(vr_db_transaction *t) {
    assert(t == &tx);
    record('R', NULL);
}

int main(void) {
    bool (*steps[])(vr_db_pool *, unsigned long *, vr_error *) = {
        vr_worker_requeue_expired_subtitles, vr_worker_reclaim_paused_media
    };
    /* Commit consumes the transaction even on failure. */
    const struct { char fault; const char *count, *trace; bool ok; unsigned long changed; } cases[] = {
        {0, "100", "BLQC", true, 100}, {0, "0", "BLQC", true, 0},
        {0, "101", "BLQR", false, 0}, {0, "1x", "BLQR", false, 0},
        {0, NULL, "BLQR", false, 0}, {'B', "1", "B", false, 0},
        {'L', "1", "BLR", false, 0}, {'Q', "1", "BLQR", false, 0},
        {'C', "1", "BLQC", false, 0}, {0, "1", "BLQC", true, 1}
    };
    for (size_t i = 0; i < sizeof steps / sizeof *steps; ++i) {
        for (size_t j = 0; j < sizeof cases / sizeof *cases; ++j) {
            memset(calls, 0, sizeof calls);
            fail_at = cases[j].fault;
            result.count = cases[j].count;
            print_sql = j == 0;
            vr_error error = {0};
            unsigned long changed = 999;
            bool ok = steps[i](&pool, &changed, &error);
            assert(ok == cases[j].ok && changed == cases[j].changed);
            assert(!outstanding && !strcmp(calls, cases[j].trace));
        }
    }
    return 0;
}
