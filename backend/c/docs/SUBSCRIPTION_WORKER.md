# Direct subscription scans: offline qualification only

`videoroll-c source-tick` (full backend build) takes one ordered due snapshot.
It does not run at API startup, in `worker-group` or as part of another role.
With normal configuration and `VIDEOROLL_V2_SOURCE_SCANNER` not exactly
`true`, it prints `source_scans_completed=0` without opening a database.
When enabled it also requires `VIDEOROLL_C_ENABLE_DIRECT_SUBSCRIPTIONS=true`
exactly and a trusted executable as described below. The extra gate is
C-specific. No setting in PostgreSQL can grant authority to start this role.

This is a **writing** command with real subprocess and RSS egress. It may
create tasks, workflows and pending download operations with the original
operation-key convention; it does not execute that queue. Keep all consumers
exclusive, including automatic and manual scans. Do not run on production:
historical clone, egress/tool qualification, drain and rollback are pending.

Rust runs flat enumeration for **every** source (including the Shorts tab for
channels), then RSS only when there are no combined flat items. There is no
RSS-only shard. The separately reviewed
[direct RSS continuation](SUBSCRIPTION_DIRECT_RSS.md) cannot stand
in for flat, and no proxy adapter is selected here. No DB flag, test macro
on the CLI, environment executable path, or generic `HELD` grants authority.

## Explicit resident

`videoroll-c youtube-subscription-worker` requires **both** flags above
exactly `true` (otherwise exit 2), with the same provider and visibility
requirements. It is not in the worker-group allow-list. It scans immediately,
prints and flushes one count per completed pass, then waits before taking
a fresh snapshot, even for empty or paused passes. The delay is measured
from completion, not a fixed grid. `YOUTUBE_SOURCE_SCAN_TICK_SECONDS` is
unsigned decimal (optional leading `+`), default 30 on missing or invalid
input, minimum 15 seconds. Monotonic one-second slices avoid deadline
overflow for large values. SIGINT/SIGTERM while idle exits 0.

Unlike a retrying scheduler, this process exits on a hold, database or
timer error, or output failure. Do not configure blind automatic restarts.
No second pass or compensating unlock is attempted on uncertain evidence.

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
Testing uses a local synthetic executable only. No external service,
installation or deployment is qualified.

## Tick outcomes

`source_scans_completed=N` counts successful reports, including empty
success. A confirmed all-provider failure is recorded and advances without
a count. Pause and busy claims are not errors. More than 4096 candidates,
unsupported mode, missing visibility, SIGINT/SIGTERM during work or unknown
results stop the pass without a count (exit 1). Invalid startup options
exit 2. Inspect durable state before retrying, including after an output
failure. A signal is cooperative and does not cancel in-flight SQL.

`YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS` is signed, default 900, minimum 60,
with values above 3600 rejected before opening the DB. The session sets
`row_security=off` so hidden evidence causes an error rather than a false
absence. Cooperative flat heartbeat uses TTL/3 clamped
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
cmake --build "$build" --target videoroll-c vr_youtube_subscription_worker_test vr_youtube_direct_rss_worker_test vr_youtube_direct_rss_wire_test vr_youtube_direct_flat_worker_test vr_source_tick_test
cmake -S backend/c -B "$build/minimal" -G Ninja -DVR_WITH_BACKEND_LIBRARIES=OFF
cmake --build "$build/minimal" --target videoroll-c
parent_net=$(readlink /proc/self/ns/net)
unshare -mn --propagation private python3 -B backend/c/tests/source_tick.py --parent-netns "$parent_net" --c "$build/videoroll-c" --wrapped "$build/vr_source_tick_test" --minimal "$build/minimal/videoroll-c" || exit 1
unshare -n -- python3 -B backend/c/tests/youtube_direct_flat_worker.py --parent-netns "$parent_net" --build "$build" || exit 1
for fixture in vr_youtube_subscription_worker_test vr_youtube_direct_rss_worker_test; do
  unshare -n -- python3 -B backend/c/tests/youtube_direct_rss_worker.py --parent-net "$parent_net" --fixture "$build/$fixture" || exit 1
done
unshare -n -- "$build/vr_youtube_direct_rss_wire_test"
```
