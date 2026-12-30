/* Noninstalled: real owner and real PG commits, no external DNS or HTTP. */
#include "../src/app/youtube_subscription_worker.h"
#include "youtube_direct_rss_transport.h"
#include "videoroll/catalog_dns.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool __wrap_vr_catalog_dns_resolve(const char *host, uint16_t port, const atomic_bool *cancel,
                                   vr_catalog_addresses *out) {
    assert(!strcmp(host, "www.youtube.com") && port == 443 && !atomic_load(cancel));
    *out = (vr_catalog_addresses){.count = 1};
    out->addresses[0].family = 4;
    assert(inet_pton(AF_INET, "8.8.8.8", out->addresses[0].bytes) == 1);
    return true;
}

rss_wire_outcome __wrap_vr_youtube_direct_rss_transport(const vr_youtube_subscription_intent *intent,
    const struct sockaddr_storage *addrs, size_t n, int64_t deadline, const atomic_bool *cancel,
    const char *ua, bool (*probe)(void *), void *ctx, vr_source_provider_delivery *reply, unsigned char **body) {
    static const unsigned char atom[] =
        "<feed xmlns='http://www.w3.org/2005/Atom' xmlns:yt='http://www.youtube.com/xml/schemas/2015'>"
        "<entry><yt:videoId>Rss0123_xyz</yt:videoId><published>2025-01-01T00:00:00Z</published></entry></feed>";
    assert(intent->phase == VR_SUB_RSS && addrs && n == 1 && deadline > 0 && !atomic_load(cancel));
    assert(ua && !strcmp(ua, "tick-fixture") && body && !*body && probe(ctx));
    FILE *trace = fopen("calls", "a");
    assert(trace && fprintf(trace, "%s\n", intent->derived_url) > 0 && !fclose(trace));
    if (!strcmp(intent->canonical_id, "PLhold001")) return RSS_HELD;
    *reply = (vr_source_provider_delivery){.kind = VR_SOURCE_PROVIDER_RSS, .transfer_completed = true,
                                            .http_status = 503};
    if (!strcmp(intent->canonical_type, "channel")) {
        reply->http_status = 200;
        reply->body = atom;
        reply->body_length = sizeof(atom) - 1;
    }
    return RSS_DELIVERY_READY;
}

bool __real_vr_db_transaction_commit(vr_db_transaction *, vr_error *);
bool __wrap_vr_db_transaction_commit(vr_db_transaction *tx, vr_error *error) {
    static unsigned commits;
    if (!__real_vr_db_transaction_commit(tx, error)) return false;
    ++commits;
    const char *drop = getenv("TEST_DROP_ACK");
    if (drop && commits == strtoul(drop, NULL, 10)) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "fixture lost acknowledgement");
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    assert(argc == 1 || (argc == 2 && !strcmp(argv[1], "resident")));
    return vr_youtube_subscription_worker_main(argc == 1);
}
