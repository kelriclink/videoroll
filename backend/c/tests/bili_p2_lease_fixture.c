/* Production queue and worker with only the external observations replaced.
 * The Python driver owns a private PG cluster and the simulated clock. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_native_queue.h"
#include "videoroll/bilibili_wire_draft.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static vr_db_pool *db;
static vr_config cfg;
static const char *mode;
static unsigned owner_reads, uploads;

static void expect(const char *sql, const char *value) {
    vr_error e = {0};
    vr_db_result *r = NULL;
    if (!vr_db_query_params(db, sql, 0, NULL, &r, &e)) {
        fprintf(stderr, "fixture query: %s\n", e.message);
        abort();
    }
    if (value) {
        const char *got = vr_db_result_value(r, 0, 0, NULL);
        if (!got || strcmp(got, value)) {
            fprintf(stderr, "%s: expected %s, got %s\n", sql, value, got ? got : "NULL");
            abort();
        }
    }
    vr_db_result_free(r);
}

vr_bili_wire_outcome __wrap_vr_bili_wire_owner_draft(const vr_bili_wire_operator *op, int64_t aid,
        const atomic_bool *cancel, char **owner, vr_error *e) {
    assert(aid > 0 && op->authorize(op->context, VR_BILI_WIRE_OWNER, NULL, NULL, 0, cancel, e));
    *owner = strdup(owner_reads++ ?
        "{\"archive\":{\"bvid\":\"BVfixture\"},\"videos\":[{\"cid\":41},{\"cid\":42}]}" :
        "{\"archive\":{\"bvid\":\"BVfixture\"},\"videos\":[{\"cid\":41}]}");
    assert(*owner);
    return VR_BILI_WIRE_OK;
}

vr_bili_wire_outcome __wrap_vr_bili_wire_upload_draft(const vr_bili_wire_operator *op, int fd,
        const struct stat *st, const char *name, unsigned workers, const atomic_bool *cancel,
        vr_bili_wire_upload *out, vr_error *e) {
    assert(!uploads++ && fd >= 0 && st && name && workers);
    /* The first three clock updates are claim, admission gate, hash. */
    expect("SELECT count(*) FROM fixture.renewals", "3");
    assert(!op->progress(op->context, 0, false, cancel, e));
    assert(!op->progress(op->context, (uint64_t)st->st_size + 1, true, cancel, e));
    expect("SELECT count(*) FROM fixture.renewals", "3");
    if (strcmp(mode, "live")) {
        if (!strcmp(mode, "expired"))
            expect("UPDATE fixture.clock SET elapsed=elapsed+interval '31 minutes'", NULL);
        else
            expect("UPDATE operation_inbox SET p2_attempt=p2_attempt+1 WHERE p2_state='uploading'", NULL);
        assert(!op->progress(op->context, 1, true, cancel, e));
        expect("SELECT count(*) FROM fixture.renewals", "3");
        return VR_BILI_WIRE_UNCERTAIN;
    }
    for (unsigned i = 1; i <= 3; ++i) {
        expect("UPDATE fixture.clock SET elapsed=elapsed+interval '20 minutes'", NULL);
        /* A separate tick runs the actual stale sweeper before each beat. */
        bool worked = true;
        assert(vr_bili_p2_native_tick(db, &cfg, cancel, &worked, e) && !worked);
        assert(op->progress(op->context, i * (uint64_t)st->st_size / 3, true, cancel, e));
        expect("SELECT p2_claimed_at>clock_timestamp()-interval '1 minute' AND updated_at=p2_claimed_at "
               "FROM operation_inbox WHERE p2_state='uploading'", "t");
        assert(op->authorize(op->context, VR_BILI_WIRE_PART, st, NULL, 0, cancel, e));
    }
    strcpy(out->filename, "fixture.mp4");
    out->cid = 42;
    return VR_BILI_WIRE_OK;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    cfg.native_bilibili_allowed = true;
    cfg.storage_root = argv[1];
    mode = argv[2];
    vr_error e = {0};
    bool worked = false;
    assert(vr_db_pool_open(getenv("DATABASE_URL"), 1, 1, &db, &e));
    bool ok = vr_bili_p2_native_tick(db, &cfg, NULL, &worked, &e);
    if (ok != !strcmp(mode, "live") || !worked || uploads != 1) {
        fprintf(stderr, "tick=%d worked=%d uploads=%u owners=%u error=%s\n", ok, worked, uploads, owner_reads, e.message);
        return 1;
    }
    assert(vr_bili_p2_native_tick(db, &cfg, NULL, &worked, &e) && !worked && uploads == 1);
    vr_db_pool_close(db);
    return 0;
}
