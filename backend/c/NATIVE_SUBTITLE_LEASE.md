# Native subtitle scheduler lease (partial, not active)

This unit migrates the DB-only **explicit task/workflow scoped subtitle** lease
claim and heartbeat, without starting the worker or claiming any other stage.
No HTTP route, native ASR/media/translation, publication, scheduler loop or
automatic production activation is added. A future executor needs original
subtitle admission/start, cancellation, success settlement and output
proof/trace lifecycle before calling this service. Its only current caller is
the isolated test executable. Ordinary failure, suspend and typed infrastructure
deferral settlement are documented below.

Original source read before implementation:

- `rust/src/main.rs` trial-worker dispatch and checks.
- `rust/src/executor.rs` trial_worker, execute Subtitle, worker_loop_inner
  (5s pause checks, 30s renewal, concurrent heartbeat/stage, trace interruption,
  suspend/defer/fail/complete).
- `rust/src/scheduler.rs` claim_scoped, heartbeat, transition, defer_claim,
  fail, queue_paused_tx, lease_seconds, stage limits and event/persistence.
- `rust/src/media/asr.rs` preferred_source, start_original_subtitle_job,
  original_job_transaction, original_progress, process, process_inner; the
  legacy subtitle mirror belongs to this stage start, **not the claim**.
- `rust/src/media/ffmpeg.rs` latest_asset_key, `social_publish.rs` explicit_input,
  `media/translation_trace.rs` interrupt; selected synthetic path stops
  before asset content/decoder/provider access.
- `rust/migrations/20261123000022_unify_pipeline_runs.sql`,
  `20261123000023_unify_operation_inbox.sql`, original bootstrap subtitle
  job schema and `rust/tests/queue_claim_limits.rs` scheduler tests. The
  compatibility views are not separate stores.

Native libpq transaction shares the original **try-advisory transaction lock**
and exact pause predicate, scope, live subtitle capacity, pending/expired
eligibility, owner/state/generation/cursor/attempt gates; original priority,
availability, creation and UUID ordering under row SKIP LOCKED. Lease and
job.claimed event commit together. No counters/legacy mirror changes occur
in claim. Heartbeat changes only the matching live primary lease and mirrors
the exact matching running legacy subtitle row (operation key/owner token),
in a second statement like Rust. A mirror error does not undo the committed
primary renewal. Stage limit is Rust integer parse/default3/clamp1..32.

Deliberately narrower than generic Rust: mixed parallel Echo/YouDub scopes
and selected Index-Echo backend return no claim (global Echo readiness may
have a network effect). A corrupted cross-task workflow link is refused
rather than leasing or renewing another task's job. Scope only; no global
cross-stage ordering or non-subtitle claims. Setting global pause does not
itself invalidate a lease heartbeat, matching Rust; the future worker loop
must perform the independent pause check and suspended-claim settlement.
No migration route credit is claimed.

Test: `VIDEOROLL_RUST_TEST_BINARY=<matching Rust binary> python3 -u backend/c/tests/native_subtitle_lease_differential.py` after building
`vr_native_subtitle_lease_test`. The script creates a random loopback
disposable PG18 and uses an external-network/process-denying guard for actual
scoped Rust trial-worker. Missing raw asset is failure before media. For
the heartbeat oracle a fixture-only delayed raw-key view raises before file
access and gives the Rust heartbeat time to renew a synthetic exact mirror.
No actual ASR/model, child process or publishing. C-only tests cover
unsupported boundaries and durable lease/claim safety; no production
credentials or services are used. No native stage completion claimed.

## Ordinary failure settlement (partial)

`vr_native_subtitle_fail` implements the original `Scheduler::fail` after
the caller has already classified a normal subtitle stage failure. The claim
now captures the immutable operation key with space for all 255 UTF-8
characters. Failure revalidates the exact Task/Workflow/Job/current stage,
generation, lease token and operation key under original lock order (blocking
advisory first, then Task → Workflow → Job), reads actual attempt budget,
and rechecks the live lease with clock_timestamp() after acquiring the Job
row lock, before any circuit/state change. A lock-only holder may push an
otherwise valid predicate past expiry, so this explicit second check prevents
late mutation even without a row update. Uses the existing stage-specific
repeated-error circuit breaker under the same transaction. Preserves checkpoint payload/result, clears native lease,
records bounded retry delay or terminal failure, protects published Task
status, updates matching original subtitle mirror (including previous
non-running status, as Rust does) while retaining progress/artifacts/heartbeat,
and atomically records job.failed_attempt. Repeated third distinct task
failure refunds only the triggering attempt and pauses the queue. Retains Rust
Unicode character limits (2000 job/flow/mirror, 1000 task, 800 audit). An
inconsistent cross-task legacy mirror or mutated operation key is refused or
left untouched rather than affecting another task. No separate translation
trace interruption is attempted here: `Executor::worker_loop_inner` runs it
before scheduler.fail. Infrastructure reason classification,
actual subtitle stage start/success and cancellation handling remain outside
this primitive; suspend/defer are distinct typed operations below. No model, media, provider or publication.

Test `native_subtitle_failure_differential.py` uses real guarded Rust scope
with selective path and missing raw asset, terminal and retry comparison,
actual three distinct-task circuit-breaker series and matching legacy
checkpoint/receipt. C-only safety tests include exact rollback on audit
failure, stale/canceled/foreign/generation/identity, concurrent once-only and
Unicode truncation plus a max-size captured operation key. No production
worker enabled.

## Cooperative suspend and typed infrastructure defer (partial)

`vr_native_subtitle_defer` implements `Scheduler::defer_claim` after the
caller has already classified the typed error or observed global pause in the
original interruptible local-worker heartbeat loop. The typed enum admits
only the original five subtitle infrastructure reasons from
`Executor::infrastructure_reason`: ASR GPU admission waiting, GPU not ready,
upstream connection unavailable, subtitle provider temporarily unavailable,
and disk space unavailable, plus cooperative suspend. It never accepts an
arbitrary error string that refunds an attempt. It does not classify errors,
query a model, invoke a process, or observe pause itself.

Infrastructure uses the blocking admission/circuit advisory before Task →
Workflow → Job (cooperative pause, like Rust, does not acquire it). Exact
task, workflow, stage, generation, immutable operation key and live lease
are fenced; the UPDATE re-evaluates wall-clock expiry after the Job row lock
has been acquired, deliberately stricter than the original transaction
`now()`. Sets pending, clears lease owner/token/until, refunds one attempt
without negative counts, preserves result/payload/checkpoint/finished time,
sets 0s immediate retry and retains last_error on pause, or 60s and exact
reason on infrastructure. Only an exact running original subtitle mirror
has status queued and lease/heartbeat cleared; progress, artifacts and
prior error remain. Atomic event and samples; GPU not ready does not record
a circuit sample. No work executes and no trace rows are interrupted here
(the existing original executor interrupts traces before calling settlement).

`native_subtitle_defer_differential.py` uses guarded scoped original worker,
synthetic DB-only pause trigger and delayed raw-key SQL, injected ENOSPC only
on the synthetic startup log directory mkdir (before any media/provider),
paired full refund/mirror/checkpoint/event/circuit behavior. All other typed
reasons are C settlement-boundary fixtures only, no actual GPU or network
provider invocation. Includes both old lease and post-lock expiry, operation/
generation/owner fences, atomic failure rollback and competing settlement
tests. No production activation.

## Per-attempt trace interruption (partial, best effort)

The original `rust/src/media/translation_trace.rs` uses the same existing
`translation_agent_runs` / `translation_agent_events` ledgers (migration
`20261123000034_original_agent_history.sql` and original trace tests).
`Executor::worker_loop_inner` drops its stage future then calls
`translation_trace::interrupt` before suspend/success/failure. This is
best-effort telemetry; a DB error is ignored and scheduler settlement
continues. The native C `vr_native_subtitle_interrupt_trace` is its separate
dormant primitive. The future caller must log/ignore a false result and
continue with the original scheduler outcome. It may be invoked when native
lease is expired/superseded because its old traces still need closure.

Matches running subtitle_translation_thinking rows with exact canonical
native job ID and lease_owner token (NOT the checkpoint native_lease field,
matching Rust). Also requires matching task identity as a deliberate safety
fence against corrupt cross-task rows. Closes all sibling requests owned by
this lease, preserving checkpoint, lease fields, result, steps, existing
events and other metadata; changes only status, error, finish/update times.
No added trace event, no global reaping/scheduler, no trace-start/stream/
finish path or media/provider calls.

`native_subtitle_trace_differential.py` uses actual guarded scoped Rust
trial missing-raw stage error; synthetic stored trace rows are attached to
actual claimed token by a fixture-only trigger. Exact existing history
comparison across Rust and C, same owner siblings, different checkpoint
lease, other type/job/owner and completed rows; trigger-rejected telemetry
in real Rust still settles the stage, C separately fails telemetry and
settles stage, no false failure or rollback of unrelated work. C-only stale
old token, successor and corrupt foreign task fence, concurrent idempotent
interruption and native state/event/circuit unchanged. No model or SSE
requests, no automatic worker activation.

## Historical original SRT reuse success → Render (partial)

Source-first comparison: `executor.rs::execute(Subtitle)` resolves explicit
input/selective/resume/preferred-source/runtime ASR gates; `media/asr.rs::
start_original_subtitle_job` starts the exact original mirror from latest
raw asset, and `process_inner` returns only `{"srt_key":key,"reused":true}`
when an existing non-current-job historical SRT is found (current native
snapshot branch has distinct multi-artifact proof/result). `process` logs
completion. `scheduler.rs::transition/settle_locked/insert_job` marks this
mirror succeeded/100/clears error and lease/heartbeat, merges empty artifacts
object, succeeds native job with that exact result and clears lease/error,
emits job.succeeded and inserts Render (max_attempts5, deterministic
operation key, pending, empty payload). Changes workflow cursor only, not
Task status. Original auto-platform validation and dubbing_enabled precedence
were read from task_manual.rs and media/dubbing.rs; Stage::after and original
storage/GC locking read from domain.rs and storage.rs. Original tests,
schema and frontend receipt/legacy subtitle access were used in earlier
native lease work.

Only the dormant scheduler settlement of an already-started local subtitle
attempt is exposed. Does not dispatch ASR/render, prepare work, create
original mirror or log, write/substitute SRT, or execute any model. Stricter
scope: exact same-task legacy `sub/<Task>/...srt` historical regular file ≤8MiB,
positive immutable asset SHA/size and current latest asset, prior lower
generation succeeded native subtitle receipt and matching succeeded original
mirror, prior workflow terminal (succeeded/failed/canceled only;
paused/unknown/running deferred), exact current generation/operation/lease,
own running original mirror with matching lease and latest raw input
key (raw file never read), Rust-owned unstopped unpublished Task. Reject
unsupported native-snapshot, selective/resume, special publication,
parallel Echo/YouDub or effective auto-dub, malformed platform list;
explicit false dubbing overrides follow original precedence. Registry row
if present must be live and exact digest/bytes. No new registration/ref
or cleanup mutation. Task→Workflow→Job and matching historical/asset/
registry rows locked; check wall clock after Job lock, after asset waits,
after bounded native nofollow descriptor hash and same-inode re-open, and
on final mutation. More restrictive than Rust historical metadata-only reuse
by design; missing evidence is not a successful native completion. Replay
only recognizes exact stored same-task receipt plus correct existing Render
identity and is read-only. New completion requires an actually inserted
Render job; any pre-existing collision (even pending/no lease) is refused
rather than adopting an unverified payload/result. Foreign/mismatched proof
fails closed. No native current checkpoint, no-speech, or arbitrary
success branch.

`native_subtitle_reuse_differential.py` real guarded scoped Rust existing
synthetic historical SRT, pre-existing immutable synthetic log file and
synthetic raw registration (raw bytes absent), dummy ASR endpoint never
queried; pause trigger upon actual job.succeeded prevents any Render or
next stage claim. Paired exact native/legacy receipt and Task/flow/Render
state, registry present/absent. C-only negative file/hash/size/namespace/
registry/receipt/owner/lease/generation/profile cases, unchanged asset row
lock crossing native expiry, concurrent idempotent/atomic event rollback.
No production dispatch or Worker loop.

## Current-job canonical SRT existing-file registration (partial)

Original `media/ffmpeg.rs::ensure_task_asset/commit_task_asset` hashes
already-written bytes, takes Task → Workflow → Job, upserts immutable
storage_objects identity and retention only if live/exact, rejects any
conflicting known asset hash/size, rechecks lease, adds workflow object ref,
inserts asset if absent, then inserts original subtitles row (current
generation, srt, zh) if absent and moves only the original six predecessor
Task states to subtitle_ready. Existing nullable asset identity fields are
not backfilled by Rust; subsequent registry proof still has actual digest
and bytes. This primitive mirrors that subset only; prepared-file install
/ rename and newly-generated subtitle result are not implemented.
`media/asr.rs::process_inner` current-job snapshot recovery reuses already
written segments/SRT/optional ASS via ensure_task_asset and builds a
different complete result than ordinary historical fallback. Fresh result
also includes quality/readability/source/timing data; cannot claim that
fresh ASR/media generation is migrated from a storage registration.

`vr_native_subtitle_register_srt` derives exact current
`v2/sub/<task>/<job>/subtitle.srt` (no arbitrary storage path). Requires
caller SHA256/size proof, nofollow regular nonempty bytes ≤8MiB, double
verification before/after locks, exact claimed native Task/Workflow/Job,
generation/operation/lease and current started legacy mirror/latest raw
input key without reading raw media, post-lock/pre/post-proof/final lease
checks, retained workdir if present, immutable storage upsert and matching
known asset identity. Extra cross-task/kind/subtitle version/format and
deleting workdir fences intentionally refuse inconsistent rows. No file
creation, overwrite, rename, media parsing/model, subtitle cue generation or
proof of ASR timing semantics; this is exact byte identity of an existing
receipt only. Original Task status updates and ledger/ref/subtitles writes
commit together. Does not change native stage state, attempts, lease,
mirror progress, result or workflow events, and cannot create Render.

`native_subtitle_register_differential.py` uses actual guarded Rust
current-job snapshot reuse from a synthetic SRT and metadata snapshot
(no actual raw media file; immutable synthetic log; ASR dummy endpoint
never accessed; pause trigger before Render claim), compare ONLY SRT
registration subset (registry/ref/asset/subtitles/version/Task). Includes
non-null/nullable existing asset proof, existing retention, published Task
protected, C-only absent asset ledger registration and concurrent idempotent
retry, bad proof/file/symlink/GC/foreign ownership/generation/lease, storage
object row lock through expiry or same-size content replacement between
hash and lock, rollback after rejected legacy subtitle insert. No claim of
complete native snapshot or newly generated settlement.

## Already registered current-job multi-artifact snapshot recovery → Render (partial)

Original `media/asr.rs::process_inner` current-job reuse branch (exported
SRT matches exact current key) ensures segments/SRT, parses the persisted
snapshot (Rust limit 32MiB), optionally ensures ASS unless export_ass=false,
and returns exactly srt_key, ass_key, segments_key, reused=true,
no_speech=false, subtitle_quality, readability, cues (quality.segment_count)
and aligned_cues (translated array length). This differs from the fresh
generation result. Original `subtitles.rs::SubtitleCue/validate/to_srt` and
`media/readability.rs::Stats/report` define timing, Unicode trimming,
segment/report counts, text size and canonical SRT format; original
`media/ffmpeg.rs::current_render_subtitles` reads current receipt rather
than task-history fallback. `scheduler.rs::settle_locked` performs the
same original mirror/job/audit/cursor/Render insert as historical reuse,
with a different exact result; shared ordinary downstream policy refuses
parallel/auto-dub/special paths.

`vr_native_subtitle_complete_snapshot` is narrower than Rust's permissive
snapshot recovery: already registered exact current-job segments/SRT/
optional ASS with positive asset SHA+size, matching live registry and workflow
role refs, matching current-generation original subtitles rows (SRT/ASS),
latest SRT key and current started legacy mirror/raw pin. Refuses workdir GC,
foreign/mismatched rows and corrupt or unsupported profiles; checks active
generation/operation/token and wall clock after Job lock, each asset/object
lock and after final proof, fresh Render insertion only (collision rollback),
exact receipt and existing Render read-only replay. Does NOT re-register
assets, change Task status, invoke ASR, generate/overwrite files, render or
switch worker. Native receipt includes exactly the original recovered fields.

Bounded synthetic snapshot parse ≤8MiB, depth ≤127, receipt ≤1MiB. Requires
explicit export_ass/translation/render_bilingual bools, no_speech absent or
false, source/translated/render_display arrays of valid nonempty timelines,
quality version/score/counts and readability output count match; snapshot's
source_video_sha256 matches latest raw ledger identity (raw video file never
read). Individual cues use original start<end/text bytes ≤20000 and support
optional secondary_text/confidence. SRT must byte-match the original canonical
Rust writer from render_display (exact timestamps, Unicode whitespace trim,
secondary lines and blank line separators), in addition to immutable SHA/size.
ASS, when requested, is verified by exact registered bytes (no style/dimension
regeneration or semantic ASS parser). All files regular no-follow same-inode
bounded and rechecked after proofs under task/asset/registry/workflow-ref
locks. This is
not a claim of subtitle generation/model quality, fresh result, no-speech or
complete worker execution.

`native_subtitle_snapshot_differential.py` actual guarded Rust current-job
snapshot with/without synthetic ASS, Unicode SRT timeline and already
registered exact checkpoint files; synthetic raw registration/no raw bytes,
immutable fixture log, dummy ASR endpoint never accessed; success-triggered
DB pause prevents Render job claim. Exact original Rust/C result/mirror/
Task/flow/next Render and replay. C negative schema/depth/quality/no-speech/
same-size valid-hash wrong timing/text/source, artifact/ref/version/GC/
owner/generation/operation/lease/parallel/auto-dub, fresh Render collision,
real object and workflow-ref row locks crossing native expiry, event rollback
and concurrent once-only commit. No media/model/network/production.

`vr_native_subtitle_lease_test fixture-tick` is a composition test only,
explicitly absent from the runtime/worker/HTTP dispatch. It requires both
the synthetic CLI marker and matching workflow fixture marker/mode, a single
scoped subtitle job and missing-raw evidence for that known failure. Mirrors
in the success case are injected by synthetic claim-event trigger (the
actual `asr::start_original_subtitle_job` profile/explicit-input/log write and
insert path are NOT migrated). Original `executor::worker_loop_inner` polls
pause before heartbeats, interrupts trace best effort after dropping the local
stage, and chooses complete/fail/suspend; this test invokes one checkpoint
and never starts a stage future. Current/historical registered proofs are
validated by the existing locked settlement functions, known missing-raw
uses original NotFound text, and a claim-trigger pause uses the original
attempt refund. No arbitrary error classifier or unsupported proof success;
failed validation remains an explicit fixture error subject to normal lease
expiry, not invented business failure. The harness is not a replacement
for original asynchronous 5s pause / 30s heartbeat, remote orchestration,
physical file registration or fresh model/media stage. Paired guarded Rust
and C test fixtures compare prior receipts, failure, pause, trace interruption,
no-claim and one-shot contention without real media or publish/render claims.

`vr_native_subtitle_refresh_fixture_start` migrates only the existing-row
conflict UPDATE of original `asr::start_original_subtitle_job`, not the entire
startup sequence. Original `executor::execute` first checks explicit input,
selective/resume, preferred captions and runtime ASR; `asr::settings` merges
effective auto profile/translate settings and workflow overrides and validates
types/formats/glossary, then `ffmpeg::profile` merges render settings.
`start_original_subtitle_job` resolves latest raw, constructs the request,
resolves or creates the canonical log via fenced atomic write, then inserts
the mirror or on exact task/operation conflict refreshes only running status,
error, lease owner/until, heartbeat/updated timestamp. This helper requires
an explicitly marked local synthetic ordinary fixture configuration (captions
off, no special branch), exact synthetic saved auto profile and empty
ASR/translate settings, existing original mirror/request/raw key pin, and
canonical existing immutable log asset with bounded checked SHA256+size.
Any existing registry object must be live with matching proof. Locks original
Task→Workflow→Job, then settings, mirror/raw/log/object, verifies post-lock
and post-proof clock, performs exact conflict UPDATE and rechecks log bytes
and lease before commit. No log creation/append, new mirror/request creation, route/profile
execution, ASR/decoder, worker dispatch or production activation. Extra
synthetic marker/profile, same raw key, immutable log proof, local source,
storage object and published-task constraints intentionally narrower.
`native_subtitle_start_differential.py` captures actual guarded Rust
existing-mirror startup transition before historical SRT reuse and compares
C exact transition and later handoff, unchanged log and preserved original
request/progress/created; refuses missing/mismatched evidence, profile and
ownership, tests actual lock crossing expiry, same-size log alteration after
initial proof and transactional trigger rollback.

`vr_native_subtitle_insert_fixture_start` adds the complementary original
startup INSERT only for exact marked local synthetic workflow configuration
(`startup_new`), explicit dummy loopback ASR endpoint and fixed synthetic
model label, empty stored ASR/translate and known default auto-profile.
Original executor dispatch in this configuration returns no preferred
captions and uses environment ASR config without provider call. Original
`SubtitleProfile::default`, `RenderProfile::default`, settings merge,
captions mode off, native model/engine selection and startup request fields
produce the exact inserted JSONB: raw input, runtime/resume false, ASR
auto/language auto/model label, translate enabled/zh/openai/口语自然 with
nullable batch/parallel/summary, bilingual false, output srt+ass and
default render plus font scales, empty artifacts, task output prefix.
The existing canonical immutable fixture log must already exist with
matching ledger SHA/size; latest raw ledger key must be the explicit
unread synthetic key (no raw media read). Shared existing-start locks,
proof, and post-INSERT hash/clock checks preserve lease identity and exact
original native job created_at, progress0, running state, operation and
heartbeat. Unlike the original combined ON CONFLICT UPDATE, this new-row
helper refuses all existing or concurrent conflicting mirrors; existing
refresh remains a separate function and marker. No credential reads,
general provider/profile resolution, creation of log bytes, media/model
execution, Worker automatic start, or route dispatch.
`native_subtitle_new_start_differential.py` captures actual guarded Rust
new INSERT before historical reuse completion, compares full request and
created/lease/state, rejects marker/config/evidence/conflicting mirror/
stopped/owner/lease/generation, tests concurrent same-token exactly one
insert, real unchanged raw asset lock crossing expiry and deferred commit
rollback/recovery. No actual inference/network/render.
Shared startup settings lock returns only setting keys; exact JSONB equality
predicates remain in PostgreSQL, no raw provider configuration is transferred.
The new CLI command refuses before libpq unless the exact disposable loopback
PG URI shape, explicit dummy environment and literal existing fixture temp
root match. Existing root must be a non-symlink directory owned by the
current effective UID with mode 0700. Rejects URI options and all inherited
PG* variable names, alternate root/symlink/mode or missing markers. The
no-connect guard verifies rejected fixture CLI calls never reach libpq's
connect path; this is defense in depth, not DB identity attestation. Existing
CLI modes are unchanged.

### New-mirror one-shot composition (test driver only)

The separate `fixture-tick-new` command composes existing transactions:
scoped claim, pause/heartbeat, real startup INSERT, trace interruption,
and historical SRT completion. The ordering follows
`rust/src/executor.rs::execute` (Subtitle dispatch),
`media/asr.rs::process` / `start_original_subtitle_job` /
`process_inner` (startup then historical SRT early return),
and `executor.rs::worker_loop_inner` (drop stage and interrupt traces
before settlement). The prior split-process startup test already proves
the request INSERT and receipt separately; the new increment is the same
one-shot lifecycle with no fake subtitle mirror-start trigger. The
observation-only capture trigger and existing trace fixture arming still
serve the synthetic oracle. No production Worker dispatcher is added.

The new command has a separate strict private Unix-only DSN boundary:
fixed encoded socket directory under an owned 0700 non-symlink temporary
root, existing socket, no extra URI options or inherited PG variables,
fixed dummy endpoint/model, exact workflow marker and fixed historical
SRT key. The proposed differential uses the previously reviewed private
PostgreSQL runner (cached image, network none, private socket, no published
ports) and fresh loopback-only namespace; trace verifies executable
arguments and only private PG Unix connections, with no unread raw-media
open. It compares actual Rust scoped Worker and C test-driver receipt,
startup projection, claim event, trace state, historical ledger, pending
Render, and replay, plus local boundary refusal and changed lease.
No real provider/media/model/render/publish, general resume/retranslate,
physical log creation, production route or schema change.

Run evidence (base 404ff3de0d92bdaaa84b39873d307e5a0ec24881):
offline -j1 C target build wc_job_HWXPTlEB0M9x8wHC terminal 0;
actual private differential wc_job_BmDl7zlCBjJc3zMq terminal 0.
Rust binary SHA256 9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d
was built from 8c265a10d8cf5ad646abe5a055201677ab93a3a2
(wc_job_b2qdiPoTUsgyb6ZP terminal 0); every change from that revision
to this base was under backend/c, with identical Rust sources and
dependencies. Test-driver SHA256 b3c17a086dc3fb6fbbbe200c3725cedec59e6dffc0b6b6cfc6c542ae726bac75.
Both original and copied binary hashes matched before and after execution;
the runner confirmed a distinct parent/PID1 network namespace with only
loopback up and no IPv4/IPv6 routes. Actual Rust/C lifecycle and no-op
replay matched, boundary refusals and changed-lease hold passed,
private Unix socket-only process trace verified, owned container and
copied binaries removed. This is narrowly scoped synthetic Worker
integration evidence, not a claim of full route contract verification
or production Worker migration.

### Fresh header and mirror startup (restricted fixture)

In Rust `media/asr.rs::start_original_subtitle_job` the absent canonical
log receives exactly `asr: native subtitle job {job} started\n` via
`atomic_write` (1645–1692), with its own Task→Workflow→Job lock, clock
fence and commit before the mirror INSERT in `original_job_transaction`.
The later `original_log` append and mutable asset registration are separate
and deliberately **not migrated** by this increment.

Separate `startup_fresh_log` configuration and private Unix fixture driver
permit only the exact synthetic claimed local work item, dummy model/endpoint,
raw ledger key (never open raw media), no preexisting current mirror, and
globally absent log asset/registry. The existing no-follow no-replace stream
installs the fixed header under the lock/clock fence; a pinned read-only
archive fd verifies the exact bytes and current single-link inode before
commit and across the second, separately locked mirror transaction.
The no-replace boundary is narrower than Rust's atomic rename, and no
unrelated file is adopted or overwritten. Before attempted header commit,
rollback may remove only the owned inode; after any attempted header commit,
retain it, including failure/uncertainty or subsequent mirror failure.
No checksum ledger, mutable append, log asset registration, settlement,
production dispatch, route, provider selection or schema change.
The preexisting immutable startup path keeps its original proof requirements.

The proposed `native_subtitle_fresh_log_differential.py` observes the actual
Rust Worker at a private BEFORE INSERT barrier: the exact header exists,
and neither current mirror nor log ledger is yet committed. Original
historical SRT reuse permits the Rust oracle to finish without opening raw
media; compare only that observed header and captured startup mirror with
C's two-transaction startup, **not** the later Rust append/settlement.
C uses a synthetic claimed work item (B64 proved actual claim separately).
The new driver additionally requires an actual namespace distinct from the
outer runner's captured pre-unshare namespace and PID 1 with only interface
lo; the outer runner and Python assert no IPv4/IPv6 routes and lo up.
Before the service write it queries a dedicated identity table with exactly
one random marker, created only in the owned private PG by the harness.
Missing/wrong identity and same-namespace claims are refused. This is
defense in depth alongside exact DSN, socket and root checks, not a
general-purpose DB authorization mechanism.
The suite also checks replay refusal, foreign/existing/symlink/hardlink/
directory/parent-symlink/ledger and registry collisions, stale/expired and
lock-wait lease, mirror INSERT and deferred mirror COMMIT failure retaining
the header, same-content inode replacement, private Unix refusal and
temporary-file cleanup. Ambiguous initial-header COMMIT outcome is handled
conservatively in source, not claimed injected/tested.

Run evidence (base 127166119c6b7530623ebda7a686108949597ad8):
offline -j1 C target build wc_job_4ujGvnmir5WhK6l- terminal 0;
actual private differential wc_job_gYN8FEnXeKEuWPby terminal 0.
Rust SHA256 9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d
from exact 8c265a10d8cf5ad646abe5a055201677ab93a3a2
(wc_job_b2qdiPoTUsgyb6ZP terminal 0); every change from that revision
to this base was under backend/c. Test-driver SHA256
cec74bd1e0184252b530227e39d22468fe03d23ee6fe445a168c28548f6a935f.
Source and copied hashes matched before and after. Actual Rust startup
prefix and full mirror INSERT matched C's two-transaction header/mirror;
C did not register a log or settle the stage; replay refused. Scoped
ownership/lease/lock-wait/mirror INSERT and deferred COMMIT rollback/
changed-inode/private-identity guards passed with no temporary remnants.
Actual parent/PID1-distinct namespace had only lo up with no IPv4/IPv6
routes; private Unix PG process traces verified, owned container and
copied binaries removed. This evidence is scoped to the synthetic
startup/header phase; no mutable log registration, full Worker migration
or full route contract verification is claimed.

### Owned fresh log append and mutable ledger (restricted fixture)

Rust `media/asr.rs::original_log` (3242–3260) uses
`original_job_transaction` to fence the worker lease, skips immutable
previous-release log assets, appends UTC RFC3339 plus the fixed message,
flushes, then inserts the mutable legacy `assets` log row if absent.
`process` (3318–3347) uses the success line
`subtitle processing finished; cues=0\n` for the historical reuse receipt
and treats logging errors as best effort. This increment is the first
synthetic log operation only, not classification or completion of a stage.

A separate `startup_fresh_log_append` marker keeps the opaque newly
installed file handle and read-only archive FD through both committed
startup transactions, then performs a third independent transaction.
The old B65 mode still releases them at startup. This new fixture context
cannot be recreated from a named path, and can attempt append only once.
Lock Task→Workflow→Job, current same-lease mirror and its exact raw/log
keys, checking generation/operation and current clock after waits.
Require global absence of log asset/registry. The bounded append helper
accepts only the opaque attempt-owned inode and archive FD, exact header
and line; pinned-directory `openat` with no-follow/nonblocking/append,
same regular single-link inode and exact pre/post bytes. The mandatory
lease guard rechecks the clock after opening/reading, immediately before
the attempted write. Verify canonical
path identity before and after append/ledger insert. A short or failed
write, inode change, insert failure, or uncertain commit never truncates
or unlinks committed header or attempted bytes. The owned storage handle
itself blocks a repeated write or destructive finish after an append
attempt. Do not retry. Initial
header creation remains atomic no-replace; append itself is mutable.

The fixed UTC success line is the only admitted payload. Register exactly
one legacy `assets` row with task/kind/log key and NULL SHA256, size and
duration; no storage registry entry. Existing mutable/immutable/foreign
ledger or any registry entry is refused, intentionally narrower than
Rust's arbitrary repeat append. C leaves native job and mirror running;
a log-operation error is not a scheduler outcome. No model, raw media,
real render/publish, production route or Worker wiring.

The proposed `native_subtitle_owned_log_differential.py` observes actual
Rust historical trial startup then final two-line log, and compares C's
startup projection, UTC timestamp within the run, normalized header and
fixed suffix, one nullable mutable ledger and no registry. C does not
settle. The prior private Unix/namespace and random identity checks are
required. A test-driver-only private advisory observation lock separates
the committed mirror from append for extra bytes/inode/hardlink/parent
symlink, lease and mirror pin, ledger/registry collisions, real Task lock
wait crossing expiry, known INSERT/deferred COMMIT failures retaining
the appended line, no retry/duplicate registration and boundary refusals.
Partial write/unknown commit are conservative source design only, not
injected claims; no disk-filling or production calls. The exact candidate
was independently reviewed and the isolated build passed. After Link
reconnected, the stopped fixture from the interrupted run (LOST, not
counted as a pass) and its uniquely attached anonymous volume were
removed by exact identity. The actual Rust/C rerun
`wc_job_gCMcjAp-TDMyzAN9` exited 0: positive two-line comparison, all
scoped post-start guards, private Unix PostgreSQL trace and owned fixture
cleanup passed. B65 startup and storage-unit regression
`wc_job_CiIYKWC_OIJ0WFyj` exited 0. Both runs verified identical pre/post
binary and source hashes, isolated namespaces with no routes and no live
media/model/account operations. This remains restricted fixture evidence;
no full Worker phase, stage settlement or complete route contract is
claimed.
