#define _POSIX_C_SOURCE 200809L
#include "subscription_resident.h"
#include "youtube_subscription_controller_common.h"
#if defined(VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY) && VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY == 1
#include "subscription_rss_provider.h"
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static bool hold(vr_error *e, const char *reason) {
    if (e && e->code == VR_ERROR_NONE) vr_error_set(e, VR_ERROR_UNAVAILABLE, "%s", reason);
    return false;
}

static bool active(const atomic_bool *cancel) { return !cancel || !atomic_load(cancel); }

static bool allow(const vr_subscription_resident_options *o, const char *uuid) {
    for (size_t i = 0; i < o->source_count; ++i) if (!strcmp(o->source_uuids[i], uuid)) return true;
    return false;
}

static bool options_ok(vr_db_pool *db, vr_db_pool *locks, const vr_subscription_resident_options *o) {
    if (!db || !locks || db == locks || !o || !o->gate.owned_database_validated ||
        !o->gate.isolated_synthetic_feed || !o->source_uuids || !o->source_count ||
        o->source_count > 256 || !o->tick_seconds || o->tick_seconds > 3600 ||
        !o->failure_cooldown_seconds || o->failure_cooldown_seconds > 86400 || !o->deliver) return false;
#if defined(VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY) && VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY == 1
    if (!!o->rss_fixture_config != !!o->rss_fixture_proxy_port || o->rss_fixture_proxy_port > 65535) return false;
#else
    if (o->rss_fixture_config || o->rss_fixture_proxy_port) return false;
#endif
    for (size_t i = 0; i < o->source_count; ++i) {
        const char *s = o->source_uuids[i];
        if (!s || strnlen(s, 37) != 36) return false;
        for (size_t j = 0; j < 36; ++j) {
            if (j == 8 || j == 13 || j == 18 || j == 23) { if (s[j] != '-') return false; }
            else if (!strchr("0123456789abcdef", s[j])) return false;
        }
    }
    return true;
}

static bool scalar(vr_db_transaction *tx, const char *sql, int n, const char *const *p,
        bool *value, vr_error *e) {
    vr_db_result *r = NULL;
    if (!vr_db_transaction_query(tx, sql, n, p, &r, e)) return false;
    const char *v = vr_db_result_value(r, 0, 0, NULL);
    bool ok = v && (!strcmp(v, "t") || !strcmp(v, "f"));
    if (ok) *value = *v == 't';
    vr_db_result_free(r);
    return ok || hold(e, "subscription coordination read held");
}

static vr_source_provider_outcome fetch(vr_db_pool *db, const char *uuid,
        const vr_youtube_subscription_intent *intent, const vr_subscription_resident_options *o,
        const atomic_bool *cancel, vr_source_provider_feed *feed, vr_error *e) {
#if defined(VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY) && VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY == 1
    if (o->rss_fixture_config) {
        if (memcmp(intent->canonical_id, "fixture", 7U)) return VR_SOURCE_PROVIDER_HELD;
        if (intent->phase == VR_SUB_RSS) {
            vr_subscription_rss_provider *rss = NULL;
            if (!vr_subscription_rss_provider_init(&rss, o->rss_fixture_config, db,
                    o->rss_fixture_proxy_port, e)) return VR_SOURCE_PROVIDER_HELD;
            vr_source_provider_outcome outcome = vr_subscription_rss_provider_read(rss, intent, cancel, feed, e);
            vr_subscription_rss_provider_free(rss);
            if (outcome == VR_SOURCE_PROVIDER_OK) {
                for (size_t i = 0; i < feed->count; ++i)
                    if (memcmp(feed->items[i].id, "fixture", 7U)) return VR_SOURCE_PROVIDER_HELD;
            }
            return outcome;
        }
    }
#else
    (void)db;
#endif
    vr_source_provider_delivery d = {0};
    if (!o->deliver(o->opaque, uuid, intent->phase, cancel, &d, e) ||
        !active(cancel) || !subscription_delivery_shape(intent->phase, &d)) return VR_SOURCE_PROVIDER_HELD;
    return subscription_fixture_decode(&d, cancel, feed, NULL);
}

/* Both fixture transports converge at intake and lease-fenced settlement. */
static bool consume(vr_db_pool *db, vr_youtube_subscription_due *claim, const char *uuid,
        const vr_subscription_resident_options *o, const atomic_bool *cancel,
        vr_subscription_resident_summary *s, vr_error *e) {
    int64_t last = 0, next = 0;
    const uint64_t interval = subscription_heartbeat_interval(60);
    if (!subscription_heartbeat_schedule(interval, &last, &next)) return hold(e, "subscription clock held");
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        vr_youtube_subscription_intent before, after;
        if (!active(cancel) || !vr_youtube_subscription_view(claim, &before) || before.phase >= VR_SUB_FEED_READY)
            return hold(e, "subscription synthetic delivery held");
        vr_source_provider_feed feed = {0};
        vr_source_provider_outcome provider = fetch(db, uuid, &before, o, cancel, &feed, e);
        int64_t now = subscription_clock_ms();
        if (!active(cancel) || now < last || (provider != VR_SOURCE_PROVIDER_OK && provider != VR_SOURCE_PROVIDER_FAILED) ||
            (now >= next && (!vr_youtube_subscription_renew(claim, cancel, e) ||
                            !subscription_heartbeat_schedule(interval, &last, &next)))) {
            vr_source_provider_feed_clear(&feed);
            return hold(e, "subscription decode or lease held");
        }
        if (now < next && now > last) last = now;
        bool accepted = vr_youtube_subscription_attempt(claim, before.phase, provider == VR_SOURCE_PROVIDER_OK,
            feed.items, feed.count, cancel, e);
        vr_source_provider_feed_clear(&feed);
        if (!vr_youtube_subscription_view(claim, &after)) return hold(e, "subscription phase held");
        subscription_event_state state = subscription_event_classify(before.phase, accepted, provider, after.phase, e);
        if (state == SUB_EVENT_NEEDS_FEED) continue;
        if (state == SUB_EVENT_HELD || !active(cancel)) return hold(e, "subscription phase held");
        if (o->rss_fixture_config && (!vr_download_queue_paused(db, &s->paused, e) || s->paused))
            return hold(e, "subscription settlement pause held");
        /* Settlement can do several DB operations; renew immediately beforehand. */
        if (!vr_youtube_subscription_renew(claim, cancel, e)) return hold(e, "subscription settlement lease held");
        char *report = NULL;
        size_t length = 0;
        vr_youtube_subscription_finish_outcome outcome = vr_youtube_subscription_finish_owned(claim, cancel, &report, &length, e);
        free(report);
        if (outcome == VR_SUB_FINISH_SUCCEEDED) ++s->succeeded;
        else if (outcome == VR_SUB_FINISH_FAILED) ++s->failed;
        else return hold(e, "subscription settlement held");
        vr_error_clear(e);
        return true;
    }
    return hold(e, "subscription phase budget held");
}

static bool visit(vr_db_pool *db, vr_db_pool *locks, const char *uuid,
        const vr_subscription_resident_options *o, const atomic_bool *cancel,
        vr_subscription_resident_summary *s, vr_error *e) {
    vr_db_transaction *tx = NULL;
    vr_youtube_subscription_due *claim = NULL;
    if (!vr_db_transaction_begin(locks, &tx, e)) return false;
    bool ok = false, acquired = false, cooling = false;
    char cooldown[16];
    (void)snprintf(cooldown, sizeof(cooldown), "%u", o->failure_cooldown_seconds);
    const char *params[] = {uuid, cooldown};
    vr_db_result *setting = NULL;
    if (!vr_db_transaction_query(tx, "SET LOCAL statement_timeout='5000ms'", 0, NULL, &setting, e)) goto done;
    vr_db_result_free(setting);
    if (!scalar(tx, "SELECT pg_try_advisory_xact_lock(hashtextextended('vr:subscription:resident:'||$1::uuid::text,0))",
                1, params, &acquired, e)) goto done;
    if (!acquired) { ++s->busy; ok = true; goto done; }
    /* A known failure and its timestamp are already atomically persisted
     * by the existing settlement. Apply this extra delay without overwriting
     * the timestamp, interval, error or release fields. */
    if (!scalar(tx, "SELECT EXISTS(SELECT 1 FROM youtube_sources WHERE id=$1::uuid "
                "AND last_scan_error IS NOT NULL AND last_scan_finished_at + "
                "($2::integer * interval '1 second') > clock_timestamp())", 2, params, &cooling, e)) goto done;
    if (cooling) { ++s->cooling; ok = true; goto done; }
    vr_youtube_subscription_result r = vr_youtube_subscription_due_claim(db, &o->gate, uuid, 60, cancel, &claim, e);
    if (r == VR_SUB_DUE_SKIPPED) { ++s->skipped; ok = true; goto done; }
    if (r != VR_SUB_DUE_READY || !claim) goto done;
    ok = consume(db, claim, uuid, o, cancel, s, e);
done:
    vr_youtube_subscription_free(claim);
    if (!vr_db_transaction_rollback_checked(tx)) return hold(e, "subscription coordination release held");
    return ok || hold(e, "subscription claim held");
}

bool vr_subscription_resident_round(vr_db_pool *db, vr_db_pool *locks,
        const vr_subscription_resident_options *o, const atomic_bool *cancel,
        vr_subscription_resident_summary *s, vr_error *e) {
    if (!e) return false;
    vr_error_clear(e);
    if (!s || !options_ok(db, locks, o)) return hold(e, "subscription resident options held");
    *s = (vr_subscription_resident_summary){0};
    vr_youtube_subscription_ids ids = {0};
    vr_youtube_subscription_result r = vr_youtube_subscription_due_list(db, &o->gate, cancel, &ids, e);
    bool ok = r == VR_SUB_DUE_READY || r == VR_SUB_DUE_SKIPPED;
    if (ok && !vr_download_queue_paused(db, &s->paused, e)) ok = false;
    for (size_t i = 0; ok && !s->paused && i < ids.count; ++i) {
        if (!active(cancel)) { ok = false; break; }
        if (!allow(o, ids.ids[i])) continue;
        if (!vr_download_queue_paused(db, &s->paused, e)) { ok = false; break; }
        if (s->paused) break;
        ++s->eligible;
        ok = visit(db, locks, ids.ids[i], o, cancel, s, e);
    }
    vr_youtube_subscription_ids_clear(&ids);
    return ok || hold(e, "subscription round held");
}

bool vr_subscription_resident_run(vr_db_pool *db, vr_db_pool *locks,
        const vr_subscription_resident_options *o, const atomic_bool *cancel, vr_error *e) {
    if (!e) return false;
    vr_error_clear(e);
    if (!cancel || !options_ok(db, locks, o)) return hold(e, "subscription resident run options held");
    while (active(cancel)) {
        vr_subscription_resident_summary s;
        if (!vr_subscription_resident_round(db, locks, o, cancel, &s, e)) return false;
        for (unsigned i = 0; i < o->tick_seconds * 10 && active(cancel); ++i) {
            struct timespec wait = {.tv_nsec = 100000000};
            while (nanosleep(&wait, &wait) != 0) {
                if (errno != EINTR) return hold(e, "subscription resident delay held");
                if (!active(cancel)) break;
            }
        }
    }
    return true;
}
