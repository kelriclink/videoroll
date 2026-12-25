# B206 /system/overview source draft

Original protected V1 route `rust/src/system_resources.rs::overview` in
`legacy_contracts.rs::core_router` protected by api authorize. Frontend
`src/web/src/api/renderManagement.ts::SystemOverview/OverviewJob/LocalRenderNode`,
`DashboardPage.tsx` five-second bounded polling and `RenderManagementPage` /
`LocalRenderNodeCard` consume full aggregate; /system/resources separately
supplies GPU/CPU/memory/disk samples. No changes to either route's registry,
HTTP handler, resource sampler or frontend.

Byte-for-byte copied Rust OVERVIEW_SQL: latest workflow per task, exact
bucket precedence, active/attention/stopped/published/completed/total/today,
native_attention; live current running native workflow, expired leases
pending and local-ready dubbing rendered as render, grouped stage counts,
40 newest jobs (running first), 6 newest attention tasks, title and progress
fields, local render admitted/encoding/waiting/queued/hardware-waiting,
historical failures1h, GPU-deferred count/timestamp, global pause and original
download-limit setting. This is read-only and never repairs task state.
Read-only transaction with statement_timeout4s and monotonic postcheck;
synchronous pool/rollback and lock timeout are not absolute cancellation.

Exact original capacity projection: download string or signed integer i64
max_concurrent, defaults2 and 1..16 clamp; subtitle3 1..32, dubbing1
1..2 plus independent CPU extra0..1 iff YOUDUB_PIPELINE_PARALLEL=1 and
backend not index-echo; render1 1..6 and publish1 1..32. Rust str::parse
optional sign/no whitespace/overflow. Existing owner config worker_count
1..32. Remove raw download_limit, retain full local_render projection.
JSON mutation clones nested object and serializes/reparses it before
copying to another document: immutable root API cannot read mutable nodes.

Typed private owner observation for exact seven env values and two fixed
systemctl show LoadState/ActiveState units (Rust host_command success UTF8
<=128KiB, timeout2s each). No actual systemd access, process spawn or host
reads. Missing/failed command yields unknown, loaded active true, loaded
inactive/failed/activating/deactivating false, other unknown. Last duplicate
line wins, CRLF semantics, active unit takes precedence over offline, unknown
when both unknown, accepting null or online AND not paused. Observer must
explicitly classify every field; omitted/uncertain ownership holds entire
snapshot, no fabricated health. The owner has no constructor, no native
observer, and constant false gate before reading args/DB/lock. Future mint
must pin immutable DB/worker count/observer/context, initialize mutex and
atomic poison false, keep owner alive through publication, drain and free
cache safely. Recheck exact owner identity after observer and on cache hit,
then after confirmed mutex unlock before any output handoff. Unlock error
poisons retained owner/cache, discards only independent client copy, never
second unlock or retry. Per-owner one serialized snapshot with 3s monotonic
cache; stale failures do not serve old result, client gets independent copy. Owner-observer timeout
postcheck, not absolute; no real host telemetry.

Source only; not compiled/tested, no DB/systemctl/route/status/production.
4MiB response/depth127/256B env conservative limits and malformed historical
serde number/UTF8/Chrono holds; original no stable ordering of ties or stage
aggregate and system timezone remain as SQL. Actual future isolated differential
must compare all bucket precedence/tasks/lease and progress cases, caps,
signed env/defaults/duplicate service lines/unknown/paused, cache hit/miss/
failure/concurrency/cancel, source/body/error parity. Native owner, genuine
service observation and full timeout/cancellation remain independently held.
