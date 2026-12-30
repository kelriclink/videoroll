# Subscription scan owner: offline qualification only

**Internal direct-only claim fencing, not a Rust worker replacement.**
No CLI or polling process is added. Use the scoped list
and claim together. Their typed mode is not authority to invoke a proxy.

Rust runs flat enumeration for **every** source (including the Shorts tab for
channels), then RSS only when there are no combined flat items. There is no
RSS-only shard. The separately reviewed
[direct RSS continuation](SUBSCRIPTION_DIRECT_RSS.md) cannot stand
in for flat, and no proxy adapter is selected here. No DB flag, test macro
on the CLI, environment executable path, or generic `HELD` grants authority.

## Direct cookie-free flat enumeration

The process provider requires `vr_subscription_worker_claim_direct_flat`
and accepts only canonical PRIMARY/SHORTS intents from that live claim.
Effective proxy, cookie material (even disabled), unsupported settings,
custom extractor configuration or ambient proxy variables hold the work.
Use a trusted, stable absolute `VIDEOROLL_V2_YT_DLP` supporting the fixed
options, default SIGCHLD, an exclusive reaper and immutable environment.
The default bare binary name is insufficient. The child receives a clean
environment and descriptors, no plugins/config/cache, and a private process
group. It must not daemonize or escape the group. This is not an egress
sandbox. The 20 MiB capture and 240 s deadline are checked cooperatively.
A confirmed failure advances one tab, not a fabricated empty success.
Loss of authority, interrupted capture or uncertain cleanup abandons the
claim. Mode is checked again on writes including RSS fallback and intake.
Only the self-exec synthetic fixture exercises this provider so far; no
external service, installation or worker startup is qualified.

## What the private executable proves

Only the noninstalled fixture compiles the scan loop, with a synchronous,
synthetic flat delivery and intercepted DNS and wire boundaries. It runs one
ordered due snapshot immediately. One-shot counts only successful reports;
a positively acknowledged all-provider failure can advance without a count.
The resident path waits **after** a completed tick, including a paused or
empty one (`YOUTUBE_SOURCE_SCAN_TICK_SECONDS`: unsigned default 30, min 15).
The signed lock TTL defaults to 900, min 60, holding values above 3600 as in
the existing C claim contract. Cooperative flat heartbeat uses TTL/3 clamped
to 15–60 seconds; direct RSS renews before DNS. This is not a background
heartbeat during arbitrary blocking work. Loss, expiration, stop or uncertain
COMMIT ends the run without release/replay. Memory cleanup does not undo an
already committed item, history record, or UUID-text/finite-time lease.

The direct-scoped list and claim project only the effective proxy mode: a
missing member falls back to startup `YOUTUBE_PROXY`; null, non-string and
Unicode-whitespace strings clear it. Nonempty strings (including malformed
ones) and malformed environment bytes are conservatively non-direct. This is
not a validator for proxy URLs, cookies or other downloader settings. The
exact JSON boolean `workflow.global_pause.paused` stops new claims, not a
source already in flight. Scoped write transactions explicitly use READ
COMMITTED and take `SHARE` on `app_settings` before the projection, including
when a settings row is absent. This blocks unrelated settings writers too;
review contention and privileges before any real activation. No DB lock
spans provider I/O. Mode and live ownership are rechecked at provider
boundaries and before durable writes; this does not detect transient changes
between probes. No schema, public route, historical backfill, or historical
diagnostic fidelity change is claimed.

## Offline verification

From the repository root, with a cached PG18 fixture image and network
namespace support, use a fresh build directory:

```sh
build=$(mktemp -d)
cmake -S backend/c -B "$build" -G Ninja -DVR_WITH_BACKEND_LIBRARIES=ON -DVR_WITH_EGRESS_FETCH_CONTRACT_TEST=ON
cmake --build "$build" --target videoroll-c vr_youtube_subscription_worker_test vr_youtube_direct_rss_worker_test vr_youtube_direct_rss_wire_test vr_youtube_direct_flat_worker_test
parent_net=$(readlink /proc/self/ns/net)
unshare -n -- python3 -B backend/c/tests/youtube_direct_flat_worker.py --parent-netns "$parent_net" --build "$build" || exit 1
for fixture in vr_youtube_subscription_worker_test vr_youtube_direct_rss_worker_test; do
  unshare -n -- python3 -B backend/c/tests/youtube_direct_rss_worker.py --parent-net "$parent_net" --fixture "$build/$fixture" || exit 1
done
unshare -n -- "$build/vr_youtube_direct_rss_wire_test"
```
