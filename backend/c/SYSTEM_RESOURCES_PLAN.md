# Native system resource diagnostics: staged migration
The original route is `rust/src/system_resources.rs::system_resources/sample`,
merged by `legacy_contracts.rs`, listed in `parity.rs`, with the ordinary
orchestrator auth boundary and no query/body. The frontend
`src/web/src/api/renderManagement.ts::systemResources` (DashboardPage and
RenderManagementPage) has a 10s timeout. `rust/src/realtime.rs` uses the same
sample function. Do not confuse these host measurements with render worker
telemetry or fabricate a healthy zero when a measurement is absent.

## First stage: pure local projection (dormant)

`system_resource_local.c` implements only the CPU/memory/cgroup/disk part
of the DTO from bounded text snapshots; no actual host file reads, commands,
DB, GPU, API, WebSocket, cache, or sampled_at. It requires the caller's
available_parallelism result, not a guess from /proc/cpuinfo. The C test
adapter is separate and refuses host paths unless the test namespace ID
and private synthetic cgroup marker are present.

- Original `parse_meminfo/mem_view`: last valid duplicate key, kB
  saturating multiply, available <= total, fallback zeros + null percent.
- Original `cpu_snapshot/cpu_percent`: first CPU line, first ten values
  parsed, first eight sum checked, idle+iowait checked; guest counters
  already included, delta underflow/zero or idle>total yields null.
- Original `cgroup_view/cgroup_memory/cpu_cores`: v2 first, v1 fallback,
  clamp usage, v1 huge sentinel unavailable; exact quota floor min
  available parallelism, at least one when quota/period positive.
- Original load parser first three floats; malformed array null, nonfinite
  values serialize null. C locale-independent decimal syntax, bounded
  tokens. Input caps and NUL-free C string requirement are conservative
  (actual kernel text is much smaller and should not contain NUL).
- Original `disk_sample/host_command`: last line of bounded successful
  UTF-8 `df -Pk -- path` output, six+ tokens, checked KiB multiplication
  and u32 percent with trailing % stripped; malformed individual values
  null, incomplete report null. Helper takes captured stdout, never
  invokes disk commands or calls potentially blocking statvfs.

`system_resource_local_differential.py` compiles exact original Rust
functions (including async cgroup_memory, cpu_cores, cpu_sample,
host_command and disk_sample) against existing compatible serde_json
and full-featured Tokio rlibs. Its test shim uses original mem/load
projection blocks and two fixed sampled CPU counters; checks original
cpu_sample returns null when the mounted synthetic source is static.
Eleven cases actually bind synthetic /proc/stat, /proc/meminfo,
/proc/loadavg and cgroup tree inside new private user/mount namespaces,
assert exact synthetic mount data, compare Rust/C JSON including real
private-mount reads, exercise fake df command only from isolated PATH.
Positive, malformed UTF-8/number, overflow/saturation, reset/no delta,
Unicode whitespace, cgroup v1/v2, quota and disk edge cases included.
No GPU/physical disk/production service diagnostics, no DB. Caller core
count from Rust reference used only to compare pure C quota arithmetic.
Host namespace unchanged and marker absent after test. ASan/UBSan/leak
tests pass. Build target `vr_system_resource_local_test` only.

## Remaining gates before route activation

1. Actual C host snapshot adapter: fixed known paths, regular fd checks,
   nonblocking bounded read, real available_parallelism matching effective
   process affinity/cgroup, cancellable 50ms sampling. Do not trust
   arbitrary fixture root or caller-supplied command paths in live API.
   Bounded subprocess runner for fixed `df -Pk --` args, 2s/128KiB
   successful UTF-8 capture, no shell, process group kill/reap on
   disconnect/deadline, sanitized environment. Preserve actual configured
   storage root path; no probing production during test.
2. Effective original DB settings `subtitle.auto_profile` via
   `settings::effective`, absent {} means Intel disabled, only exact
   bool true selects configured INTEL_GPU_RENDER_DEVICE (nonblank default
   /dev/dri/renderD128). Original Rust sample caches by this device key
   for 3s (after DB query), shared HTTP/WebSocket, no duplicate scans.
   Implement bounded off-lws asynchronous worker/cache with correct
   cancellation/refcount/context drain and independently measured health
   responsiveness, not synchronous proc/command reads in event loop.
3. Intel GPU diagnostic source `gpu_sample`: preserve full DTO and Chinese
   details; exact /dev/dri/renderD[digits], metadata then vendor 0x8086,
   PCI/device/driver/slot symlink resolution, no arbitrary device paths.
   `pmu_sample` fixed /usr/bin/intel_gpu_top JSON stream second complete
   object within 2s/512KiB; only engines with unit % and finite 0..100
   busy values, maximum engine usage, never per-client/PID info.
   Synthetic private-mount fake executable/device/sysfs tests only,
   including stream timeout/oversize/invalid/truncated, process cleanup.
   Missing measurements null/unsupported; do not pass sysfs counters as
   PMU or claim full GPU parity without real acceptance later.
4. NVIDIA original `nvidia_sample`: separate 10s cache under mutex,
   two fixed nvidia-smi queries via 2s/128KiB bounded runner; parse exact
   eight-column CSV rows, finite nonnegative metrics else null; failed GPU
   query entire null. Up to 64 compute-process rows, pid+used memory and
   role classification from private bounded cmdline only; never output,
   log or retain full command lines. Test synthetic CLI and fake proc
   paths in isolated namespace, no actual GPU invocation.
5. CUDA readiness from root-owned atomic /run/videoroll-gpu-readiness.json
   <=4KiB, exact JSON integer sampled_at_unix, age 0..300 inclusive;
   unavailable vs invalid vs stale preservation, stale/future ready null.
   Security review trusted file path/type/bounds and output keys; fake
   private mount fixture only, do not read actual production readiness.
6. Full envelope sampled_at RFC3339, nvidia sampled_at original chrono,
   GPU null vs disabled vs unavailable distinguishes; original query/auth
   semantics, storage-path and device changes, cache invalidation and
   concurrent health/disconnect tests; frontend 10s budget, source Rust
   runs CPU/Intel/NVIDIA/disks concurrently, not serial 2s commands.
   Compare exact synthetic projections and real host snapshots only after
   separately authorized read-only test; timestamps and dynamic counters
   tolerance explicitly scoped. Verify WebSocket sharing/realtime path
   separately. Route remains not_started until all enabled fields have
   genuine implementation; no fabricated placeholder DTO or route exposure.

## Second stage: bounded synthetic command adapter and role projection

`system_resource_probe.c` is a separate dormant test-only adapter for the
original finite `host_command` call sites, not Intel PMU streaming:

- Exact original argv: `df -Pk -- path`, NVIDIA device query for index,
  name, total/used/free memory, GPU utilization, temperature and power,
  and NVIDIA compute query for pid/used memory; no shell or arbitrary command.
- Requires explicit /tmp synthetic fixture directory, exact private mount
  namespace ID and marker, regular executable; no PATH resolution or host
  binary. Test harness bind-mounts fake binaries inside private user/mount/
  PID namespace, checks both namespace IDs differ from host. It supplies
  only synthetic arguments and scenario files. No actual GPU, df, or
  process command line measurement.
- `posix_spawn` fixed argv, LC_ALL=C, no inherited application environment,
  stdin/stderr /dev/null, closefrom>=3, own process group. Only default
  SIGCHLD ownership accepted. Nonblocking stdout, 2s monotonic deadline,
  hard 128KiB cap before accumulating more, UTF-8 validation, empty output
  valid, null output on nonzero/timeout/cancel. Poll observes cancellation
  every <=20ms between reads. Leader retained waitable via WNOWAIT until
  group killed and leader reaped, including output EOF before exit and
  leader exit before descendant closes inherited pipe. No stderr or command
  log. Future production integration must explicitly review trusted
  executable resolution, inherited environment needs, signal ownership,
  child escaping its group, kernel uninterruptible I/O and process
  lifetime; test fixture admission is not a live command trust policy.
- Separate role-only classification mirrors original precedence (CUDA ASR,
  Demucs, TTS/resident, generic) with ASCII case-insensitive search over
  synthetic byte strings, embedded NUL and invalid UTF-8. >64KiB falls back
  generic. Returns static role string only, never full cmdline. No system
  process reader. Original actual NVIDIA CSV row/process parsing and 10s
  cache remain to migrate. Intel second-object streaming subprocess remains
  a separate stage (do not treat a one-shot command as equivalent).

`system_resource_probe_differential.py` compiles the original Rust
`host_command` and role expression with full Tokio from a locally
compatible existing rlib, then compares exact synthetic stdout digest/
length or failure on 12 argv/capture cases, 12 synthetic role inputs,
including UTF-8, NUL, exact cap, over cap, nonzero, empty and timeout.
C-only stronger safety cases verify cancellation, descendant with inherited
stdout timeout, descendant with stdout closed on leader success killed,
no inherited sentinel environment or descriptor 199, marker/namespace
rejection before spawn. PID namespace lets harness inspect just synthetic
child stat and reap adopted zombies. ASan/UBSan/leak tests passed. No
absolute host GPU command, user cmdline, DB, production config, HTTP/WS,
or route changes; executable not linked into server.


### Process ownership review correction

The synthetic supervisor now distinguishes child-running (waitid succeeds,
si_pid=0), exact exited child (si_pid=owned pid), and any errno/mismatched
identity. It refuses <=1, retries EINTR, never sends direct or group signals
after ECHILD/unproven ownership, re-observes before cleanup even after prior
successful observation, and reports unavailable if cleanup cannot establish
ownership. It mirrors the approved downloader WNOWAIT/one waitpid
ownership pattern. The sole-waiter invariant remains required for a future
live process: no external reaper between final verification and group
signal. In the actual private PID namespace an LD_PRELOAD test reaps the
exact synthetic leader at first observation and separately at final cleanup;
also injects mismatched si_pid after exact external reap and invalid pid1
spawn. All return unavailable, trace no SIGKILL, independent sentinel
remains alive. Existing fake command, role, cancellation, group/FD/env
and namespace tests remain passing. ASan/UBSan/leak repeat omits only
the interposition hook (loader order), which is mandatory in normal run.
Still no live process path.

## Third stage: pure GPU public projection (dormant)

`system_resource_gpu_projection.c` implements only projection of supplied
synthetic buffers, not device sampling. NVIDIA input caps 128KiB each,
strict UTF-8, explicit lengths (embedded NUL preserved in data); GPU query
missing/invalid gives whole null, valid empty GPU CSV gives empty devices,
missing/bad process CSV gives empty processes. Original `nvidia_rows` exact
8 columns, Unicode trim, u32 index, finite nonnegative numeric fields else
null, name string (including empty). Process parser original first 64 lines
counted even malformed, first comma split, u32 pid and u64 MiB; role-only
classification from caller-provided synthetic specimens, no process reader
or cmdline output. CSV numeric token capped at 127 bytes, conservative for
malformed/oversized tokens; typical CLI decimals tested, not exhaustive f64
decimal rounding parity. JSON output capped at 4MiB.

Intel `pmu_engines` and original buffered stream inner loop: skip ASCII
whitespace/open array/comma, parse exactly first two complete JSON values,
discard initialization sample and later bytes, return only second sample
engines. Input 512KiB cap, strict yyjson parsed prefix, original 127-container
depth limit, scalar boundary check. Sort decoded engine names (Rust map
order), duplicate-last root/engine/field keys, unit exactly '%' and finite
numeric 0..100 busy; null if no valid engines. Never output per-client names,
PID, raw report, or other fields. Original streaming runtime reads variable
chunks; this helper is the **fully buffered prefix projection**, not a
live stream state machine. Before activation distinguish incomplete prefix
from complete second report without engines or malformed report, carry
offset/seen across actual partial reads, verify chunk boundaries and total
deadline/process reaping. Do not substitute polling until any successful
engine sample, which would violate second-report semantics. GPU metadata/
sysfs checks, cache, actual command runner trust, CUDA readiness and full
HTTP/WS endpoint remain separate gates.

`system_resource_gpu_differential.py` compiles exact original Rust
`nvidia_rows`, process iteration/role expression (only host cmdline read
replaced with synthetic PID map), `pmu_engines` and stream inner loop
with an already buffered prefix, using existing serde_json rlib. 19 NVIDIA
and 45 Intel exact public JSON projections including malformed/overflow/
NUL/UTF-8/cap/64-line, Unicode order/duplicate keys/invalid busy/first-sample
ignore/second-complete/trailing garbage/partial/depth/scalar boundaries.
ASan/UBSan/leak passed, bounded test only. No actual GPU, user cmdline, DB,
host command, server API or runtime activation; no production route count.

## Fourth stage: pure CUDA readiness and Intel cache key

Original `cuda_readiness` reads a root-owned atomic status file generated by
`deploy/rust-native/nvidia-device-preinit.sh::publish` (ready/reason/timestamp).
The producer can repair device nodes and allocate CUDA; it is source context
only, **never run or read the real readiness file in this stage**. C helper
takes raw synthetic bytes + explicit UTC Unix seconds. Missing file or
invalid UTF8 => ready null/probe_not_available; valid UTF8 but >4096 bytes,
invalid JSON, nonobject/missing/non-i64 sampled_at_unix => ready null/
invalid_probe. Integer lexical validation (including serde_json -0 is f64)
and 127-container bound. Age 0..300 inclusive fresh returns entire trusted
value (including arbitrary extras and unusual ready/reason types as Rust
does); future or older uses overflow-safe saturating-difference-equivalent
test and overrides only ready/reason, retaining timestamp/extras. Nested
duplicate-last decoded keys preserved. Compact semantic JSON, not exact
byte formatting of floating values. Output cap 16KiB. Synthetic test
adapter enforces exact temp fixture parent/marker and O_NOFOLLOW regular
file, bounded 4097 read; rejects unmarked/symlink. One explicit conservative
difference: original reads whole file as UTF8 before checking size; if
invalid UTF8 occurs only past cutoff, original probe_not_available vs
bounded C invalid_probe, both ready null. No unbounded read to match
reason. Future actual file reader needs root-owned regular nofollow safe
path and schema/output trust review, race/mode/cap/deadline.

Original `sample` key extraction reads exact effective
subtitle.auto_profile.use_intel_gpu bool true only; env var absent,
invalid UTF8 or all Unicode whitespace uses /dev/dri/renderD128, otherwise
retains original untrimmed value. New pure helper takes serialized profile
and supplied env bytes; no DB/env read, no device open, no cache. Profile
cap1MiB/env cap4KiB conservative; caller must supply valid env-compatible
text (env NUL cannot occur); oversized or invalid profile fails closed.
Cache hit TTL/key lifecycle and shared HTTP/WS sampler still not implemented.

`system_resource_readiness_differential.py` compiles exact original Rust
readiness logic with synthetic file path and injected clock, and exact key
expression with synthetic env. 51 exact CUDA cases +76 exact key vectors
cover missing/invalid/UTF8/size/boundary timing/extreme i64/future/duplicate
keys/stale preservation and bool/whitespace/invalid UTF8/untrimmed env.
Explicit oversized late-invalid-UTF8 difference asserted, not hidden.
ASan/UBSan/leak passed. No real readiness/device/probe process or service,
no route, no DB, no actual cache; test target not linked to server.

## Fifth stage: dormant bounded snapshot/cache coordination

Original `system_resources.rs::sample` looks up effective settings before
taking one shared HTTP/WebSocket mutex; cache entry keyed by Option<String>
device, fresh <3s from completed sample. Key mismatch replaces the one
entry, not multi-key LRU. Original `nvidia_sample` independently holds a
mutex, caches its Value (including null on command failure) for <10s from
completion; a full cache hit does not refresh NVIDIA even when NVIDIA TTL
has elapsed. Original `realtime.rs` sends `system.resources.sample` from
the same sampler. No runtime HTTP/WS or actual resource snapshot here.

`system_resource_cache.c` is a test-only one-worker coordinator, using
opaque synthetic numeric tokens instead of fabricated resource JSON.
FIFO bounded 1..8 total queued+active handles. At queue head rechecks
latest full key/TTL; same-key waiters reuse only if no earlier distinct
key has replaced it. Clock callback and fixture callbacks supplied by
tests; clock must be thread-safe/nonblocking. Monotonic fake ms stamps
on completion; backward fake clock invalidates conservatively. Independent
NVIDIA token/null cache retained if its callback completed before later
full sample fails/cancels; abandoned NVIDIA callback result not cached.
Full failed/canceled/timed-out callback cannot publish cache; successful
completion CAS linearizes against caller cancel. Job handles hold refs,
poll is nonblocking, optional 1ms..10s absolute deadline (0 rejected); queued canceled/expired waiters pruned, active
callback retains capacity until actual return even if public state
canceled. Poll receives caller time in same monotonic domain; worker
checks injected time at callback boundaries. No preemption of blocked
callback: future actual probe must observe cancel and have own bounded
deadlines. Conservative BUSY/timeout/rollback policies differ from
original unbounded Tokio mutex waiter behavior. Stop marks handles and
notifies worker, bounded real monotonic wait max10s; destroy refuses
until actual worker exits, join then free; caller handles remain valid
after manager free. Caller must serialize destroy against new API calls,
and retain callback arg until drain. All callbacks outside manager mutex
except cheap clock; no server/event-loop pointers.

Source-derived exact original TTL/key condition expressions compared
15 fake-time synthetic sequence tokens against Rust oracle, injecting
only elapsed time/token fixture. Real C tests: eight concurrent callers
share one sample, distinct FIFO keys force separate samples, strict 2999/
3000/9999/10000 boundaries, full-hit independent NVIDIA expiry/null,
completion stamp, callback failure/no stale fallback, rollback/cancel/
timeout, queued prune/saturation, late abandoned result not cached,
shutdown while noncooperative fixture blocked and surviving handles.
Five repeated suites, ASan/UBSan/leak and TSan all pass. Test target only;
no host sampler, no DB/GPU, no HTTP/WS route. Current synthetic nv then
full callback sequence is cache policy, not original concurrent
CPU/Intel/NVIDIA/disks execution scheduling. Live integration must run
bounded probes concurrently, respect shared sample/cache ownership,
settings before lock, clock/cancellation semantics and frontend 10s
budget, plus previous trusted diagnostic and PMU streaming gates.

## Sixth stage: synthetic complete envelope and shared sample integration

`system_resource_envelope.c` composes the prior reviewed local, NVIDIA/
PMU and CUDA projections into the exact original full ResourceSample JSON
field set using **supplied synthetic inputs and sampled-at strings only**.
Pure Intel metadata projection preserves optional device null, valid
/dev/dri/renderD[digits], missing metadata, non-Intel vendor, available
Intel slot/driver/PCI/model, repeated 0x trim, PMU-supported max engine
usage (including zero), and original Chinese detail; no actual device
metadata or driver access. NVIDIA nonnull fragment receives its own
timestamp; null stays null. Public resource event fixture constructs
original `realtime.rs` v/type/event_id/topics/name/data with injected
synthetic UUID. Does not create real WebSocket events.

Original source-extracted Rust oracle runs `sample_uncached` full DTO,
`gpu_sample`, `nvidia_sample`, `disk_sample`, `cuda_readiness`, and
event expression. Only fixture paths/clocks/PMU buffered read/synthetic
PID map substituted; actual CPU/mem/cgroup reads are bound synthetic
/proc/cgroup paths inside private user/mount/PID namespace, original
cpu_sample static counters => null. Rust metadata/canonicalize/readlink
uses temporary synthetic sysfs directory and driver link. Fake df and
nvidia-smi binaries in private bind-mounted marked bin, original Rust
PATH and reviewed bounded C fake command adapter exercise same fixed
argv. Never real GPU, device command, actual user cmdline, actual /run
readiness or production settings. Seven exact full JSON+event cases:
Intel disabled/invalid/missing/non-Intel/available+valid PMU/zero
usage/PMU unavailable, missing PCI/driver, NVIDIA unavailable,
missing/stale/future CUDA, cgroup v1 fallback and unavailable disk.

C test runner creates dormant shared cache manager: synthetic first
HTTP-like request produces full JSON fixture held by test, second
WS-like at fake 2999ms reuses same snapshot token (exactly one full and
NVIDIA collection), event data exactly same JSON. Actual cache TTL,
concurrency and teardown tested in prior independent manager tests.
ASan/UBSan/leak full fixture pass. Native server does not link this
envelope or previous dormant resources modules. This is the first
end-to-end synthetic DTO acceptance, not live route or WS support.

Remaining cutover gates: integrate trusted bounded **live** read adapters
and real available_parallelism/privacy review, secure device/sysfs and
root-owned readiness file handling, NVIDIA role reader bounded to owned
scope, incremental Intel streaming (need-more/completed-null/invalid,
arbitrary chunks, timeout/group ownership), actual parallel collect
scheduling within UI 10s deadline, real settings/HTTP auth and shared
WS event lifecycle/cache shutdown integration. Synthetic collectors run
serially in the test (deterministic mock commands), not a claim of
runtime timing or full original concurrency. No placeholder production
response; route inventory stays not_started, no contract_verified.

## Seventh stage: isolated test-only HTTP adapter, not production activation

The default production C route is still explicitly unsupported:
`backend/c/src/contracts/legacy_routes.c` remains not_started/inventory_only
for /system/resources; unchanged `server.c::dispatch_request` falls
through to 501 "C handler is not migrated yet" after ordinary routing/auth.
No partial GPU null success is substituted for a required live sampler.
The new listener is a SEPARATE test executable
`vr_system_resource_api_fixture_test`, never linked into `videoroll-c`.

Shared synthetic collector moved to `tests/system_resource_fixture.c/h`
used by prior envelope CLI and test listener. It requires exact temp fixture
root marker, matching mount namespace and private mounted cgroup marker
before any fixed /proc/cgroup access. Actual bounded regular fd reads of
the mounted synthetic /proc/stat before/after 50ms, /proc/meminfo,
loadavg, v1/v2 cgroup files happen only inside cache worker, not LWS event
loop. Available parallelism input from reference is retained, not yet a
native live OS/cgroup parallelism implementation. Actual df/NVIDIA fake
commands use reviewed synthetic bounded adapter with fixed args and marker.
Intel metadata, buffered PMU, readiness and timestamps remain synthetic
fixture fields; no live hardware, real user cmdline, /run state, or GPU
process. Sequential fake command collection to exercise delay/cancellation
does not prove original parallel sampler timing.

Standalone LWS fixture listener refuses a network namespace ID mismatch
or any interface besides lo, uses explicit private loopback/random non-
production port. Test harness creates fresh user/mount/PID/network
namespaces, verifies IDs differ from host, brings up private lo, and
installs synthetic mounts and fake executables. GET health public;
resource and synthetic event wrapper require fixture-only token and use
the reviewed actual bounded cache worker, timer polls nonblocking and
session close cancels/releases owned handle. Response copied/written on
LWS loop, no worker holds WSI/session pointer. The event route is ordinary
synthetic HTTP test response, NOT a WebSocket subscription; neither
synthetic token nor fixture auth precedence claims production auth parity.

`system_resource_api_fixture_differential.py` compiles previous exact
original Rust full synthetic sample/event oracle, then compares actual
LWS full JSON/event responses. Four concurrent resource/event callers
share one delayed fake sample (four fake commands), fifth 503 saturation,
health <0.5s during active delay, missing fixture token401 and unknown
route404; cached event no new commands; after TTL disconnect while fake
df active then retry starts a new pair, canceled sample not cached;
separate active shutdown while worker blocked cancels and drains <3s.
Final ASan/UBSan/leak full test passes. Prior seven original Rust full
envelope cases rerun with actual private mounted proc/cgroup collection,
exact. No actual HTTP/WS production route, no DB or real hardware.

**Next review gate (before any production route enabling)**: implement
live trusted fixed-path read adapter and effective available_parallelism,
trusted bounded child executable policy (no synthetic marker/path in
production), actual concurrent collectors/strict total deadline, live
Intel incremental PMU parser (complete-null vs need more, arbitrary
chunks, process ownership), bounded private NVIDIA role read, root-owned
readiness path/schema, metadata/sysfs validation, real settings query
before lock, server-owned off-loop cache with actual immutable snapshots
and cancellation/cleanup, ordinary orchestrator auth + real WS shared
subscriber cache (not fixture token/event HTTP alias). Verify using
separate synthetic API fixtures, then only separately authorized read-only
host metrics acceptance. Keep 501 if any mandatory sampler or lifecycle
gate is missing; never allow test-only adapter as a production fallback.

## Eighth stage: bounded native local FD collection adapter

`system_resource_local_collect.c` is a reusable **dormant** CPU/memory/
cgroup collector, extracted from the actual private fixture adapter. It
takes caller-owned already-trusted proc/cgroup directory FDs, or -1 for
unavailable root, never opens a host root path itself. It acquires only
fixed known filenames via openat with CLOEXEC/O_NOFOLLOW/O_NONBLOCK and
regular fd check; v1 memory/cpu parent opened separately as nofollow
directory, no arbitrary path. Text cap+1 detects truncation (512KiB proc
stat/meminfo, 4KiB load/cgroup); NUL or unreadable/oversize inputs are
unavailable rather than prefixes. Original first valid CPU snapshot
required before 50ms absolute monotonic delay, checks cancellation and
absolute deadline throughout wait and between operations. First invalid
skips second read. Original cgroup v2 valid memory or parsed cpu quota
pair (including zero quota/period) skips respective v1 reads; fallback
only when needed. Caller provides native available_parallelism result;
native Rust std-equivalent affinity/cgroup hierarchy computation still
not implemented. Caller attaches separately bounded df stdout/configured
media path, no actual disk command in this module.

Absolute CLOCK_MONOTONIC deadline max10s, same clock used by future
worker; on cancel/timeout/allocation/resource failure owned partial
snapshot freed, no success. Ordinary missing data yields original pure
projection fallbacks. Returned snapshot owns raw strings, explicit clear
required; caller keeps FDs alive for synchronous collector call.
O_NONBLOCK is not a hard bound for arbitrary regular filesystem (e.g.
remote mount or D-state), so future live production adapter must verify
trusted kernel proc/cgroup FS and approve FD acquisition; this helper
cannot authorize live path or arbitrary reads. It is compiled only into
test targets, not production server. Previously reviewed fake command
adapter remains synthetic-only.

`system_resource_local_collect_differential.py` runs five actual Rust
source-extracted async CPU/mem/cgroup snapshots against native C collector
in new private synthetic mount namespaces. Dynamic CPU case uses inotify
on synthetic stat inode to update same-length A->B after actual first
read; both original 50ms sample and C exact nonnull delta, static sample
null, first-invalid skips second, UTF8/overflow/zero/quota/cgroup fallback.
C safety tests pre/during cancel, deadline expiry, nofollow file and
v1 parent symlink, FIFO, oversize cap+1, v2 success skips v1, missing root
fallback; no real proc data outside synthetic fixtures, no GPU/user
cmdline/actual disk/readiness. ASan/UBSan/leak pass. Reused by the
reviewed synthetic envelope/LWS fixture, prior seven full envelope,
private API concurrency/health/disconnect/shutdown and eleven local
projection cases rerun. Default production route unchanged 501,
no fabricated GPU availability.

## Ninth stage: dormant native Linux available_parallelism

Original VideoRoll `cpu_cores` starts with Rust std
`thread::available_parallelism()` and then its own explicit root quota
floor. Installed Rust toolchain is 1.96.1 (31fca3adb); its source package
was not installed at the runner paths, so audited official Rust std
[Linux affinity and cgroup source](https://doc.rust-lang.org/stable/src/std/sys/thread/unix.rs.html)
and [API semantics](https://doc.rust-lang.org/std/thread/fn.available_parallelism.html),
plus local libc sched.h and measured actual installed binary behavior.
Native C dormant helper implements fixed cpu_set_t sched_getaffinity
count, min quota (at least1), online sysconf fallback when affinity
unavailable/empty; fallback arithmetic tested with supplied values.
Original project explicit root quota clamp stays separate in existing
local projection. Target current Linux 64-bit usize semantics.

C uses only caller-supplied trusted directory FDs (proc/self, cgroup root,
optional approved v1 mountpoint map), no host path acquisition. Membership
prefers cpu-controller v1 over v2, v2 requires leaf cgroup.controllers
then walks leaf-to-root min finite cpu.max floor with literal-space and
early-stop semantics; v1 standard cpu then cpu,cpuacct, first existing
hierarchy, negative/invalid quota unavailable, Unicode trimmed numeric
quota/period min ancestors; mountinfo fallback match cpu controller,
bind subpath prefix removed, only exact externally approved mountpoint
FD (never chase arbitrary mountinfo paths). Nofollow each directory
component/final regular nonblocking bounded file; membership64KiB,
mountinfo512KiB, individual4KiB, max64 path components/name255,
8 approved mount mappings/256 mountinfo fields. Reject traversal,
escaped/ambiguous malformed path and symlink, unavailable quota uses
unlimited as Rust unknown. Conservative divergences in malformed/oversize
files, symlinks and unapproved custom mount paths explicitly tested; no
claim complete arbitrary mount hierarchy parity. Future live FD/mount
trust validation, absolute collection deadline/cancel and actual
parallel sampler still required; no real sysconf failure-path host
experiment.

`system_resource_parallelism_differential.py` runs actual installed
Rust std minimal oracle versus native C on 24 synthetic v1/v2/hybrid/
ancestor/floor/unlimited/literal-space/early-stop/UTF8/standard mount/
mountinfo bind-prefix fixtures. Entire synthetic /proc/self and
/sys/fs/cgroup bind-mounted inside private user/mount namespace; pin
only private test child to at most four process-allowed CPUs (no host
settings change, no actual /proc data). Verify quota directly and
Rust/C native estimate exact; pure fallback six vectors. Additional
five C-only traversal/symlink leaf/controllers/FIFO/cap guards, unapproved
custom path refusal. ASan/UBSan mounted run passes with leak detection
off because fake entire /proc deliberately hides sanitizer process/task
files; separate LSan-enabled FD-only run of same 24 quota fixtures +
5 safety guards with synthetic affinity arithmetic passes, no live
resource reads. Full route not_started, helper test-only and existing
full envelope still uses injected base until separately integrated native
FD/affinity adapter. No actual GPU/host cgroup/DB/API access.

### Native affinity integrated into private resource envelope
The original sample_uncached invokes cpu_cores, which first obtains
std::thread::available_parallelism and then applies the independent
root cgroup quota fallback. Both estimates now run natively in the
test fixture worker (trusted synthetic proc/self FD, cgroup FD).
No reference base is passed as a command-line argument. The entire
/proc is privately mounted with the fixture's stat/meminfo/loadavg and
self/cgroup hierarchy; a required marker on the real directory
proc/self (nofollow) prevents the fixture opening ordinary host
proc/self. Namespace IDs are checked in the Python private mount/PID
harness before mounting synthetic proc; its namespace symlinks only
preserve those IDs for the fixture's checks, not production proof of
kernel filesystem identity. Private net fixture additionally verifies
loopback-only interfaces. Pins affect only the private child.

Ten full source-extracted Rust/C envelopes include native v2 ancestor
limits, unlimited, v1 leaf membership, legacy root fallback and the
existing GPU/metadata cases; missing synthetic proc/self marker
rejects the entire fixture before sampling. The private HTTP fixture
changes a synthetic leaf quota from two to one after initial cached
snapshot, checks the old cache remains stable, and after expiry and
canceled request checks the fresh sample exactly matches a separately
executed original Rust oracle. Concurrent health, bounded admissions,
one shared sample and active shutdown still covered. No production
route, WS, auth or hardware activation. Actual CPU affinity estimate
and hierarchy primitives still lack live trusted FD acquisition and
absolute deadline/cancel integration for arbitrary host hierarchy;
GPU collectors and original concurrent probe timing remain unresolved.

### Intel PMU actual synthetic streaming child and envelope integration

Source reviewed: `rust/src/system_resources.rs` `pmu_engines`,
`pmu_sample`, `gpu_sample`, `sample_uncached` and `sample` (effective
`subtitle.auto_profile` lookup, device key, completion-age 3s cache;
independent 10s NVIDIA cache), `realtime.rs` resource event, and the
frontend `src/web/src/api/renderManagement.ts` ResourceSnapshot and
10s fetch. Existing GPU metadata qualification, CPU/local projections,
and off-loop private cache stay unchanged. The original PMU starts
`intel_gpu_top -J -s 200 -d drm:<device> -o -`; the first report may
only initialize, and the second successfully parsed value terminates
even if its engine projection is null. The parser skips original ASCII
whitespace, '[' and ',' between values; scalar stream-boundary rules,
max depth127, duplicate-last engine keys (sorted), units, finite 0-100
percent and private client/PID suppression remain enforced.

Native `vr_resource_pmu_feed` parses append-only prefixes with the
existing yyjson public API (no in-situ writes), explicit MORE/DONE/
INVALID/ERROR. It retains original consumed offset and number of
complete values; incomplete input reattempts the remaining prefix, as
original Rust does. Terminal null is a successful projection distinct
from EOF/incomplete or syntax refusal; trailing bytes after the second
value are not interpreted. A hard 512KiB accumulated read cap is tested
*before* parsing each incoming chunk, including a whole read crossing
the cap; reads are at most 8192 bytes. The original single-buffer
projection delegates to the same parser. yyjson may fail earlier on a
malformed raw UTF-8 string byte than serde validates the completed
string; this is a conservative refusal, never a successful projection.

The existing private synthetic probe supervisor now supports exactly
the trusted fixture's `intel_gpu_top` path (no host PATH), validated
`/dev/dri/renderD<ASCII decimal>` argument, fixed original argv,
sanitized environment and FD inheritance. It consumes each nonblocking
pipe read before the child exits and immediately kills/reaps the
proven-owned process group at a terminal sample/refusal. Its monotonic
2s deadline and cancellation remain bounded; successful parsed null
does not wait for stdout close or child exit. No raw output returned by
the PMU adapter; only the public JSON fragment. The private envelope
fixture calls the actual synthetic child only for detected Intel
metadata (device admission again precedes spawn), passes the projected
fragment to envelope composition, never reinterprets raw bytes across
chunk boundaries. Its original Rust oracle now executes the original
async PMU with only the executable path substituted to the marked,
private, fake bin directory; no real GPU or host read.

`system_resource_pmu_stream_differential.py`: 2248 exact source-
extracted Rust/C per-chunk traces, two explicitly verified earlier
safe invalid-UTF8 refusals (no projection either side), every split
on short vectors, duplicate/depth/Unicode/number/literal/terminal null,
8192 and 512KiB boundary cases, and 8 actual original async fake
Intel process scenarios (early second sample/null/malformed, ignored
trailing invalid byte, EOF, 2s timeout, exact cap and oversize).
Cancellation, descendant-group kill/reap, invalid device and missing
namespace/fixture admission also pass. Existing 19 NVIDIA/45 buffered
Intel projections, ten full original ResourceSample/event envelopes,
private LWS full JSON/concurrency/health/auth/disconnect/drain and
12 original fake command/role cases plus existing external-reap
ownership guards rerun. No real hardware, runtime route or production
configuration touched. The full route remains not_started / 501;
trusted live local-device and kernel mount/FD acquisition, total
deadline and parallel probe orchestration, authenticated public
HTTP/WS/cache lifecycle and deployment acceptance remain separate.

### Trusted Linux kernel root FD acquisition (dormant provider)

The original `rust/src/system_resources.rs` reads fixed `/proc/stat`,
`/proc/meminfo`, `/proc/loadavg`, cgroup v2 root memory/cpu quota then
v1 memory/cpu fallback; native Rust std available_parallelism also
consults the current process's cgroup membership and mount info.
Previous C `system_resource_local_collect.c` and
`system_resource_parallelism.c` deliberately accepted injected private
test directory FDs and used nonblocking nofollow opens. Those opens
alone do **not** exclude a regular file or directory bind mounted
inside a trusted root. They remain unchanged for synthetic fixtures.

New `system_resource_kernel_fd.c` implements actual Linux kernel-FD
admission, independent of test markers. Root names are a closed enum:
`/proc`, `/sys/fs/cgroup`, and the explicitly named v1 cpu,
cpu,cpuacct, memory controller paths. Fixed absolute root acquisition
uses `openat2` with O_PATH/NOFOLLOW/CLOEXEC/DIRECTORY and
RESOLVE_NO_SYMLINKS/NO_MAGICLINKS (root acquisition itself must cross
its mount). `fstatfs` requires PROC_SUPER_MAGIC or CGROUP{,2}_SUPER_MAGIC
as appropriate; `statx` on pinned FD with AT_EMPTY_PATH additionally
requires type, inode, STATX_MNT_ID and supported STATX_ATTR_MOUNT_ROOT.
Proc root additionally needs the kernel root inode 1 and the current
process's numeric PID matching `readlinkat("self")`; it never follows
the self symlink. Current process acquisition is a numeric directory
open on that same pinned mount.

Only one nonempty basename <=255 bytes per child; reject "."/"..",
slash, symlink/magic link and cross-mount lookups with
RESOLVE_BENEATH|NO_SYMLINKS|NO_MAGICLINKS|NO_XDEV. Directory handles
are O_PATH, regular file handles nonblocking readonly. Verify each
child's actual type, filesystem magic, mount ID against its parent;
parent identity also checked again before every open. Handles own
their descriptor; no path reopen after root acquisition, no unguarded
fallback if syscall/attribute support unavailable. Borrowed directory
FDs are only for identity/introspection; never pass these to old
synthetic unguarded collectors. A future live collector must route
every fixed-file/subdirectory/membership-component open through this
provider, enforce the collection deadline, and separately review the
mount namespace/device trust and v1 controller mapping. Unsupported
or ambiguous layouts (including a v1 tmpfs aggregator) are held; only
explicit controller mount paths are candidate v1 roots, not proof of
controller membership. No arbitrary mountinfo-supplied path follows.

Tests run in a separate user/mount/PID namespace with a freshly
mounted proc for its PID namespace; only actual FD identity and open
admission are tested, **no proc/cgroup metric contents are read**.
Same-FS proc file bind, foreign regular/FIFO bind, foreign PID
directory overmount, magic/symlink/traversal/refused file type,
wrong filesystem roots, fake ordinary roots and proc-subtree root
bind are rejected. Pinned original proc and process FDs continue
to open their own mount's verified children across a path overmount.
Fresh additional private cgroup namespace plus an actual newly
mounted read-only cgroup2 at a temporary empty directory, then a
private bind to fixed /sys/fs/cgroup, provides a positive kernel
identity test including readonly flag and no-cross-mount child
checks; no cgroup controller/member modifications or content reads.
This proves the new private namespace's visible cgroup2 mount,
not the enclosing host's cgroup tree. Whole genuine kernel filesystem
bind roots can be valid; FS/mount identity does not establish the
global cgroup root or controller membership. v1 kernel positive
qualification remains unperformed; fake ordinary/symlink/FIFO v1
candidate roots are denied. If new cgroup namespace/mount is
unavailable on another runner, the test reports explicit skipped
positive qualification rather than probing its existing real mount.

This module is built only in a dedicated private identity test
target. The original C local collector and parallelism fixtures
remain separate and are regression-tested. No production route,
database, HTTP, real GPU, host metric, or deployment change; the
217-route counts and GET /system/resources not_started stay unchanged.

### Opt-in bounded kernel local collector (not a live route)

Original source reviewed: `rust/src/system_resources.rs`
`parse_meminfo/mem_view/cgroup_view/cgroup_memory/cpu_snapshot/
cpu_percent/cpu_sample/cpu_cores/sample_uncached/sample` and
`realtime.rs` resource snapshot event. First CPU snapshot must parse
before the original 50ms second sample; Linux guest counters are
already counted in user/nice. Memory uses KiB x1024 saturating
conversion, MemAvailable, v2 max/current (clamp used to total), and
v1 fallback in the original. CPU cores uses supplied OS parallelism
then root v2 quota floor/min before v1 fallback; invalid/unlimited
does not invent a quota. Load average first three values; original
host read failures leave unavailable fields. Existing C projection
and its public ResourceSnapshot shape remain unchanged.

`vr_resource_local_collect_kernel` is a genuine opt-in acquisition
function on previously acquired opaque kernel root handles. Provider
stores root-origin role and root-vs-child tag; revalidates pinned
proc FS/mount/inode/current numeric PID and cgroup2 FS/mount.
Required proc root, optional cgroup2 root; process-directory handles,
wrong root role, missing proc or an unqualified v1 root fail before
any metric read. Actual v1 controller root mapping/qualification is
outstanding: kernel opt-in never performs v1 lookup, while old
synthetic collector retains original fallback. Caller's OS
parallelism estimate is still supplied, not sampled here.

The fixed field mapping in the kernel adapter has only stat,
meminfo, loadavg; memory.max/current and cpu.max. Every open goes
through `vr_resource_kernel_child` (strict openat2/no-link/no-cross-
mount and actual FS/mount/type check); only the verified regular FD
is borrowed for read, then its owned handle is closed. No arbitrary
path or raw directory input, no bypass into legacy openat.
`system_resource_local_collect_core` shares exactly the bounded
acquisition/delay/snapshot ownership between the old private
synthetic adapter and kernel mode: 512KiB proc stat/meminfo,
4096 byte smaller fields, cap+1 whole-field rejection, embedded
NUL refusal, EINTR handling, 50ms monotonic CPU delay, cancellation
and absolute deadline checks around file operations, at most 10s
from call. Snapshot cleared on failure/cancel/timeout, missing or
rejected ordinary metric becomes unavailable rather than fake.
Legacy synthetic v1 subdirectory opened once only on its original
v2 fallback, with cancellation/deadline checked after opening.
Kernel pseudo-files use nonblocking read but this still cannot
promise a hard timeout if the kernel syscall itself stalls; total
parallel probe orchestration remains a separate requirement.

The private test executable links `--wrap=read` and the wrapper
has **no real-read forwarding**. A freshly mounted private proc
still may expose host-global CPU/memory/load data, so even in
that namespace **no actual metric contents are read**. Instead
each actual verified kernel FD is checked by readlink path and
fstatfs/type, then receives exact known synthetic byte fragments
including EINTR, never reads from the file. A separate private
cgroup namespace and newly mounted read-only cgroup2 verifies
all three actual v2 field FDs (mask 7 on this runner), no cgroup
writes. If absent on another runner, only actual available
fields can be admitted; never substitute synthetic mounted files
for kernel trust. Three source-extracted Rust pure DTO comparisons
(proc only, v2 capped, v2 unlimited) with injected bytes/caller
parallelism are exact. Additional wrong-role/root, pre-cancel,
in-read cancel, expiry/oversized deadline, not taking second CPU
sample when first invalid, NUL/cap, observed 50ms second sample
and all target private regular/FIFO/same-FS bind overmounts with
**zero read calls** verify the actual guarded acquisition path.
Old 5 original Rust/C local snapshots, original synthetic full
resource envelope and private LWS fixture, and actual kernel root
identity regression are rerun. No real host telemetry, live
production route/HTTP/WS/GPU/DB or service change; GET
/system/resources still not_started, no contract status promotion.

### Owned local snapshot cache and opt-in sampler

Original `sample(state)` reads `settings::effective("subtitle.auto_profile")`
on every request, derives the optional Intel device key, then uses the
single awaited FIFO-like mutex and a completion-stamped 3s snapshot
cache. NVIDIA has its separate 10s completed cache. An effective setting
failure does not return the previous cached snapshot. Original resource
event and HTTP callers share the same sample function.

The existing bounded single-worker cache now has an opt-in immutable
JSON mode alongside its unchanged synthetic token API. A sampler must
transfer allocated complete NUL-terminated JSON <=64KiB or failure (its
provided buffer is freed on failure/late cancellation/expiry). It
receives the job's absolute deadline in the supplied monotonic clock
domain. JSON mode has no NVIDIA token callbacks: this is only a local
fragment, not the full GPU/disk ResourceSample. Queue/worker capacity
1..8, FIFO key recheck, optional key distinction, completion TTL and
pending/cancel/timeout/stopping state use the same coordinator.
Cache and successful job each own separate refcounted immutable value;
each successful value poll transfers a further caller ref. Value
retention survives cache replacement/job release/worker shutdown until
last explicit release; no raw pointer cast into token. On a failed
completion CAS, no cache publication and owned job-held ref is released
when job drains. Old token mode remains independently tested.
Outstanding caller-held references are intentionally caller-owned,
not constrained by queue occupancy; each value itself is bounded.

`vr_resource_local_sampler_create` is an actual opt-in adapter using
trusted proc/optional cgroup2 roots, caller-supplied parallelism and
`vr_resource_local_collect_kernel` with the actual job deadline, then
the existing pure local JSON projection. There is no disk command,
GPU/device read, NVIDIA or CUDA readiness path. Caller retains source
context/opaque owned roots until shutdown/drain. A profile-loader
callback is invoked on every request before cache admission, even
fresh hit; it transfers NUL-terminated effective profile (missing row
represented as {}; callback failure or invalid JSON fails). Existing
Rust-compared key projector handles bool/UTF8/default and env string;
embedded NUL key/oversize fail closed. Callback is an off-event-loop
dependency-injection boundary for future DB loader, not a live DB
adapter. The elapsed profile read/key projection is deducted from the
request timeout; the callback itself must be bounded by its caller.
No original full ResourceSample or production HTTP/WS claimed.

Tests use actual pinned kernel collector on fresh private proc,
with all read calls linker-wrapped to synthetic content and no real
read forwarding; original cgroup2 wrapped fixture still verifies
private read-only v2 root and zero reads through fake mounts. Owned
mode shows two submitted requests share one local value while both
profile loads run; profile failure despite fresh cache, distinct key
refresh, and both held values still accessible after job/manager drain.
Independent fake-clock owned cache checks exact completion TTL,
null/empty key, replacement retention, capacity/backpressure, cancelled
and timed-out callbacks not published, oversize and failure refusal.
Original token cache TTL/key/failure/cancellation/drain remains in
parallel with actual Rust source-derived TTL decision regression.
No actual host metric content, model/platform, production change, or
new route registration; GET /system/resources remains not_started.

### Actual effective resource settings loader (read-only, no live route)

Original source `rust/src/settings.rs::effective` selects raw
`value_json` for a single key, missing row becomes {}. Resource
`sample` indexes the entire decoded serde_json Value, and only
literal boolean true at use_intel_gpu enables its optional device
key; a failure in the ignored parts of the stored Value is still
a failure **before** considering the fresh 3s cache. Existing C
`subtitle_auto_profile_read` normalizes public defaults and is
not equivalent. New `system_resource_settings.c` calls the fixed
key in a single read-only PostgreSQL snapshot. It does not return
the raw profile, and does not use the normalizing API.

The SQL materialized bounded row + recursive JSONB walk validates
the entire stored Value before selecting its bool. Require UTF8
server/client encodings, canonical JSONB text <=1MiB, <=32768
visited value nodes and <=127 nested containers, matching the
serde default container limit. Numeric jsonb text must be
canonical finite decimal without exponent and <=128 chars:
all such numbers are within the finite normal magnitude range
of serde's float/integer decode; conservatively hold larger
or ambiguous numerics even if Rust could accept. PostgreSQL
JSONB validates JSON/UTF8 strings/keys and canonicalizes duplicate
keys. Recursive expansion stops at depth128; input byte/node/depth
guards hold oversized values, and exactly two boolean result
columns (valid/enabled) leave the DB. No raw secret/data key or
ignored value transferred to C. Byte cap is on the canonical
text when materialized in PostgreSQL, not a hard pre-decompression
server-memory guarantee. Valid false and missing row produce {}.
JSON true at root or string true is not enabled.

Loader uses caller's absolute monotonic deadline <=10s and
cancellation gates, read-only transaction, server statement and
lock timeouts scoped via transaction-local set_config derived from
remaining milliseconds, then commit or rollback; failures never
yield a profile, no persistent session config. Existing synchronous
libpq acquire/BEGIN/query/COMMIT/ROLLBACK cannot promise a hard
client-side I/O deadline or cancel in-flight network I/O; server
timeout and post-operation gates are explicit, no live route
claim. Caller must run off-loop; caller cancellation after job
returned uses existing cache cancel API. Actual
`vr_resource_local_sampler_submit_db` invokes the loader through
the existing profile-before-cache adapter every request, deducts
profile work from admission budget, and holds stale/fresh cache
on read/guard error (no new job and no stale reply).

Private disposable PG fixture requires the harness-minted loopback
DSN with randomized password/ephemeral port, exact expected URL and
orchestrator network namespace (not a fresh network namespace), rejects
all PG* libpq environment overrides before connect, and verifies the
random synthetic marker before writes. The harness scrubs PG* and
tests refusal without gate and with a PGHOSTADDR override.
Private disposable PG fixture tests original source serde Value
decode/key projection on synthetic stored JSONB text (never real
settings); exact missing/null/nonobject/string/bool/true/duplicate/
Unicode/ignored overflow/depth boundary, deliberate finite/byte/node
cap holds. Only minimal bool is returned by actual C loader; rows
unchanged. Separate actual DB-to-cache admission test injects a
synthetic local JSON fragment, does not sample host metrics:
fresh hit still reads profile, true key refresh, ignored overflow
failure despite fresh cache, held table lock timeout and rollback
with transaction-local settings restored, cancellation, cached
same key after recovery. No true host/GPU/DB production access,
no route registration, no full ResourceSample claimed.

### Owned full synthetic envelope from the guarded local collector

The original Rust `sample_uncached` projects CPU/memory/cgroup and a disk
pair together with Intel, NVIDIA, CUDA readiness and completion timestamp
into one eight-key object. `sample` reads the profile first, uses the
optional device as the 3s cache key and stores the completed object.
The existing owned local sampler instead returned only a local fragment;
the older whole-envelope fixture composed input snapshots outside it.

`vr_resource_full_fixture_create` is a separate dormant test-only
composition. It uses the actual bounded trusted FD collector on each
cache miss, attaches caller-retained immutable synthetic disk specimens,
then invokes the already Rust-compared envelope projector to transfer the
complete JSON into the owned cache. No actual GPU, readiness or command
read is added. An enabled device key must match its specific supplemental
fixture key, while absent profile means a null Intel object. No unrelated
key borrows fixture data, no failed/deadline/cancelled result gets
published. The inherited owned cache 64KiB bound remains a conservative
hold on large complete samples. The existing local-only target and DB
settings loader remain unchanged. This is not actual full resource
sampling: separate NVIDIA 10s probing cache, disk commands and device
metadata/readiness acquisition remain pending, as do live route/WS gates.

The dedicated target wraps every C read to static synthetic bytes only,
opens actual guarded proc FDs in a private PID/mount/user namespace,
and tests profile-before-cache, shared immutable values, changed key,
foreign metadata-key refusal, retained cache on failure, short deadline,
cold cancellation and retained refs after drain. The original Rust oracle uses the previous
full source-extracted fixture (synthetic proc/cgroup/device and fake
command executables, fixed clock), fixes the supplied parallelism to 8
to match C, and checks both entire enabled/disabled output objects.
No real host telemetry, production DB, or live route access.

### Independent owned NVIDIA JSON subcache (synthetic only)

Rust `nvidia_sample` holds its own mutex, reuses both valid public values
and literal null for 10 seconds after completion, and stamps the cache
only after the two synthetic-query results have been decoded; native
query failure publishes null. The outer `sample` holds the 3s
device-key cache separately, so even a new Intel key or failed full
sample must not re-probe an already fresh NVIDIA result. A cancellation
during the later full sample may leave the earlier completed NVIDIA
result in cache. Original actual commands and process-role acquisition
remain deliberately out of this component.

`vr_resource_cache_create_json_nvidia` adds an opt-in two-callback owned
JSON mode alongside the previously tested token and local-only modes.
The worker alone holds the independent bounded immutable NVIDIA fragment;
a full sampler borrows it only for the callback and copies it into its
owned result. The fragment is completion-stamped and independent of
Intel key. A successful literal null is a cached unavailable sample;
internal callback failure or empty/oversize owned text is not cached.
Both callbacks must return valid public JSON and transfer even error
buffers; cache enforces ownership and byte cap as in local-only mode,
not JSON parsing or hardware-data validity. Cancellation before the
NVIDIA completion check does not publish late data; a cancellation
after that independent check may retain the completed probe even if
full completion fails. Old full values remain independent owned snapshots
and survive NVIDIA replacement and shutdown. No live caller changed,
no device or command probe, no new route or registry state.

Dedicated pure test checks 15 actual owned values against original
Rust source-derived TTL/key/null oracle, completion stamp independent
of request-start time, failure and oversized refusal, literal null reuse,
retention across replacement/drain, a cancelled blocked probe and a
timed-out full callback after independent probe completion. Existing
token and local-only cache regression must be rerun after this shared
coordinator change; full fixture and local/DB integration behavior
otherwise unchanged.

### Cached public NVIDIA fragment in complete synthetic resource envelope

Original Rust system_resources.rs::nvidia_sample builds the public
sampled_at/devices/processes object once (or literal null), stamps its
own 10s completion cache, and returns/clones that Value. The enclosing
sample_uncached uses it unchanged in the full eight-field object whose
sampled_at is independently generated; sample caches full Value by
optional Intel device key and 3s completion TTL after profile read.
realtime.rs::serve calls the same source. Dashboard consumes public
NVIDIA devices/processes; TypeScript currently types the full sampled_at
and devices/processes but not the nested NVIDIA sampled_at wire field.
No fake host sample.

New vr_resource_nvidia_envelope_project stamps the existing pure
public NVIDIA projection at supplied synthetic probe time exactly once.
vr_resource_envelope_project_cached_nvidia composes the full envelope
from borrowed immutable public fragment (including previous timestamp
or null); raw GPU/procs, role specimens and nvidia_at are not consulted
by cached composition. It validates projected object schema (exact
top-level and devices/processes keys, numeric ranges/type, allowed
role, finite nonnegative metrics, 64-process limit) or literal null,
rejects unqualified fragment, copies into owned full JSON. The old
projector delegates both steps with its original required inputs;
no cache lifecycle or existing raw source behavior changed. Existing
8MiB envelope cap and independent 64KiB owned cache limit unchanged.
No actual NVIDIA/Intel/file/FD probe, no real metric reads, DB, live
HTTP/WS or route activation.

Dedicated pure fixture combines the actual existing two-cache
coordinator and new full projection with synthetic static local fields,
synthetic changing NVIDIA CSV/role/timestamps, optional invalid Intel
keys, readiness JSON and deterministic monotonic clock. Original Rust
source-extracted nvidia_rows, process role projection (injected synthetic
specimens instead of fs), cache hit checks, pure CPU/memory/cgroup/load/
disk/GPU-invalid projection and full sample object (provider/timestamps
injected) compare all 15 full values at exact TTL/key boundaries,
literal null persistence, independent nested timestamp and new query.
Direct fixture also verifies legacy projection unchanged when passing
its projected fragment to new path even with raw NVIDIA inputs absent,
unqualified fragment rejected, completed NVIDIA retained after failed
full sample and returned owned full references survive cache drain.
No live provider, query, file/FD/device or actual telemetry used.
