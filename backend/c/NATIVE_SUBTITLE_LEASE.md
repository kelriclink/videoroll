# Native subtitle scheduler lease (partial, not active)

This unit migrates the DB-only **explicit task/workflow scoped subtitle** lease
claim and heartbeat, without starting the worker or claiming any other stage.
No HTTP route, native ASR/media/translation, publication, scheduler loop or
automatic production activation is added. A future executor needs original
subtitle admission/start, cancellation/suspend/fail/settlement and output
proof/trace lifecycle before calling this service. Its only current caller is
the isolated test executable.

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
