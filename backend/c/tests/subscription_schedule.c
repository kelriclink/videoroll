/* White-box test: start after claim, stop before settlement. Link neither
 * a database driver nor a transport. Keep both gates local to this TU. */
#define VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY 1
#define VR_YOUTUBE_SUBSCRIPTION_TICK_REVIEWED_FIXTURE_ONLY 1
#include "../src/services/youtube_sources.c"
#include "../src/services/youtube_subscription_tick.c"
#include <assert.h>

static char ids[][37] = {"00000000-0000-4000-8000-000000000001"};
static bool owned;
static unsigned checks;
static vr_source_provider_feed decoded;
static vr_error err;

/* Accept only the timeout and ownership probe. No SQL writes. */
struct vr_db_transaction { int unused; };
struct vr_db_result { size_t rows; };
static vr_db_transaction transaction;
static vr_db_result result;
bool vr_db_transaction_begin(vr_db_pool *db, vr_db_transaction **tx, vr_error *e) {
    (void)db; (void)e; *tx = &transaction; return true;
}
bool vr_db_transaction_query(vr_db_transaction *tx, const char *sql, int n,
        const char *const params[], vr_db_result **out, vr_error *e) {
    (void)e; assert(tx == &transaction);
    if (!n) assert(!strcmp(sql, "SET LOCAL statement_timeout='5000ms'"));
    else {
        assert(n == 2 && strstr(sql, "SELECT id FROM youtube_sources") == sql);
        assert(strstr(sql, "scan_lock_owner=$2") && strstr(sql, "scan_lock_until>clock_timestamp()"));
        assert(!strcmp(params[0], ids[0]) && !strcmp(params[1], "synthetic-owner"));
        ++checks;
    }
    result.rows = owned; *out = &result; return true;
}
size_t vr_db_result_rows(const vr_db_result *r) { return r->rows; }
void vr_db_result_free(vr_db_result *r) { (void)r; }
void vr_db_transaction_rollback(vr_db_transaction *tx) { assert(tx == &transaction); }
bool vr_db_result_affected_rows(const vr_db_result *r, unsigned long *n) {
    (void)r; (void)n; abort();
}
bool vr_db_transaction_commit(vr_db_transaction *tx, vr_error *e) {
    (void)tx; (void)e; abort();
}

/* Typed fixtures stand in for parsing process/HTTP bytes. */
vr_source_provider_outcome vr_source_provider_decode(const vr_source_provider_delivery *d,
        const vr_source_provider_cutoff *cutoff, const atomic_bool *cancel,
        vr_source_provider_feed *feed, const char **detail) {
    (void)cutoff; (void)cancel; (void)detail;
    if (!d->transfer_completed) return VR_SOURCE_PROVIDER_FAILED;
    *feed = decoded; return VR_SOURCE_PROVIDER_OK;
}
void vr_source_provider_feed_clear(vr_source_provider_feed *feed) { *feed = (vr_source_provider_feed){0}; }

static vr_youtube_subscription_due claim;
static vr_youtube_subscription_tick tick;
static void start(void) {
    scan_feed_clear(&claim.feed);
    claim = (vr_youtube_subscription_due){.type="channel", .token="synthetic-owner", .phase=VR_SUB_PRIMARY};
    strcpy(claim.uuid, ids[0]);
    tick = (vr_youtube_subscription_tick){.claim=&claim, .ids={.ids=ids, .count=1},
        .state=VR_SUB_TICK_NEEDS_FEED, .heartbeat_at=INT64_MAX};
    owned = true; checks = 0; vr_error_clear(&err);
}
static void deliver(vr_youtube_subscription_phase phase, bool ok,
        vr_youtube_subscription_item *items, size_t count, vr_youtube_subscription_tick_state expected) {
    vr_source_provider_delivery d = {.kind=phase == VR_SUB_RSS ? VR_SOURCE_PROVIDER_RSS : VR_SOURCE_PROVIDER_FLAT,
        .transfer_completed=ok, .http_status=phase == VR_SUB_RSS && ok ? 200 : 0};
    decoded = (vr_source_provider_feed){.items=items, .count=count};
    vr_source_provider_outcome outcome;
    assert(vr_youtube_subscription_tick_accept(&tick, 0, ids[0], phase, &d, NULL, &outcome, &err) == expected);
    assert(vr_youtube_subscription_tick_get_state(&tick) == expected);
}
int main(void) {
    vr_youtube_subscription_item videos[] = {
        {"fixture0001", true, 100, 0}, {"fixture0001", true, 300, 0}, {"fixture0002", true, 200, 0}
    };
    start();
    deliver(VR_SUB_PRIMARY, true, videos, 2, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_SHORTS, true, videos+1, 2, VR_SUB_TICK_SOURCE_READY);
    assert(checks == 2 && claim.input_count == 4 && claim.feed.count == 2);
    assert(!strcmp(claim.feed.items[0].id, "fixture0002"));
    assert(!strcmp(claim.feed.items[1].id, "fixture0001") && claim.feed.items[1].published_at == 100);

    start();
    deliver(VR_SUB_PRIMARY, false, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_SHORTS, false, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_RSS, true, videos, 3, VR_SUB_TICK_SOURCE_READY);
    assert(claim.phase == VR_SUB_FEED_READY && claim.feed.count == 2 && checks == 3);
    assert(!strcmp(claim.feed.items[0].id, "fixture0001")); /* RSS preserves order */

    start();
    deliver(VR_SUB_PRIMARY, true, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_SHORTS, false, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_RSS, false, NULL, 0, VR_SUB_TICK_SOURCE_READY);
    assert(claim.phase == VR_SUB_FEED_READY && !claim.feed.count && !tick.expected_failed_feed);

    start();
    deliver(VR_SUB_PRIMARY, false, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_SHORTS, false, NULL, 0, VR_SUB_TICK_NEEDS_FEED);
    deliver(VR_SUB_RSS, false, NULL, 0, VR_SUB_TICK_SOURCE_READY);
    assert(claim.phase == VR_SUB_FEED_FAILED && tick.expected_failed_feed && checks == 3);

    start();
    deliver(VR_SUB_PRIMARY, true, videos, 1, VR_SUB_TICK_NEEDS_FEED);
    owned = false;
    deliver(VR_SUB_SHORTS, true, videos+2, 1, VR_SUB_TICK_HELD);
    assert(err.code == VR_ERROR_CONFLICT && claim.feed.count == 1 && !tick.expected_failed_feed);
    owned = true;
    deliver(VR_SUB_SHORTS, true, videos+2, 1, VR_SUB_TICK_HELD);
    assert(checks == 2 && claim.feed.count == 1); /* no replay on held owner */
    scan_feed_clear(&claim.feed);
    puts("PASS subscription_schedule: flat dedupe, RSS fallback, empty, all failed, lease loss/no replay");
    return 0;
}
