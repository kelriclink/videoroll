# B124 original native SAU batch receipt reconciliation (source-only draft)

Private parent 028b7543 combines B106 a16ae47a standalone fixture-only
lifecycle and exact stable B89 54ed1a01 prepared admission. Existing B80
production risky-cancellation batch reconciliation is reused, not rebuilt
as another table or synthetic success function. No B118 source overlaps.
No compile/test/DB, credentials, media, CLI/browser, account/platform
network, Worker execution/dispatch, deployment or status promotion.

## Original source scope

Rust sau_worker_native_v1.rs::claim/finalize/finish/recover verifies native
outbox+inbox+publish job identity and lease, records actual terminal
receipt preserving previous_response/previous_result, clears all three
ledgers' leases, then checks current Rust parent owner/not stopped/canceled
and original restart generation. For a batch it uses
bilibili_batch_reconcile_v1.rs::reconcile_native_sau instead of standalone
task update. The original terminal ACK only acknowledges matching prior
rows, never re-settles business. B106 had explicit holds for batch claim,
finish, expiry recovery.

New batch enable is hard-off unless a separately reviewed build sets
numeric VR_ENABLE_QUALIFIED_SAU_BATCH_LIFECYCLE=1 in BOTH fixture lifecycle
and shared service; no repository target defines this. B106 remains
noninstallable EXCLUDE_FROM_ALL default-OFF with exact marker and distinct
network/mount namespaces, Unix PostgreSQL, bounded timeouts, full owned
fixture verification externally mandatory before any actual qualification.
No HTTP or production caller. Default nonbatch and batch holds remain;
standalone B80 risky cancellation normal behavior unchanged.

- Batch claim after original task/account/job/event/inbox lock order and
  pending/ready recheck. Lock exact batch with task ownership and conservative
  expected-target membership and size/count bound before acquiring any
  three-ledger lease. Missing/malformed identity cannot become new work.
  No actual browser or provider; start remains hard-off, SQL asset snapshot
  is not file proof. Expired branch never reacquires lease.
- Finalization maintains exact owned batch id (nullable comparison instead
  of nonbatch-only null) in original prewrite full identity and publish
  update; other ledgers agree. Only B106's before-start failed and expired
  uncertain outcomes are permitted. No fabricated submitted/published or
  receipt_verified=true. No credential result or update.
- If current original task-generation fence still true, same transaction
  calls gated native SAU batch aggregate instead of nonbatch status.
  Recheck exact fixture marker/namespace/socket, task/batch/job/event and
  original operation key, all three exact terminal states written in this
  top-level transaction (physical xmin low 32-bit XID, no savepoint fixture),
  cleared leases/completed result/no external evidence, current task owner
  generation/not stopped/not canceled. Cannot re-settle arbitrary previously
  acknowledged job. Original outer B106 still checks exact leased triple
  first and all errors rollback entire receipt and aggregate. Historical
  expiry permits generation=None as Rust. C terminal ACK untouched.
- Original reconcile_native_sau determines native_events only for
  rust-mixed-v1 or rust-auto-bilibili-v1 batch runtime. Legacy batch aggregate
  and parent settlement still occur, but no native finished/cleanup event,
  and never Python dispatch. Existing B80 shared reconcile gains this bool;
  old cancellation passes true exactly. Original latest updated/created/id
  target precedence with outcomes fallback and demotion of unverified
  submitted, per-platform/account currentness across all historical batches,
  Task status/error aggregate, native finished event and latest-current
  +24h cleanup dedup when all succeeded, and exact auto_parent
  generation/ticket/state/event transitions all reused. Historical marker
  batches ignored as before, malformed target list holds. Parent settlement
  from batch receipts after B118 awaiting matches exact original ticket.
  Only native_pending DB admission; no consumer/dispatch/cleanup execution.
- Additional synthetic-only bounded history/Value/depth/count (1024 batches,
  2MiB combined relevant JSON, 4096 jobs in target batch), qualified
  expected component, current-transaction terminal xmin and finite
  Chrono constraints are conservative holds and not asserted as parity.
  B80 production dynamic path is not given fixture caps.

Future actual isolated verification: old nonbatch and terminal ACK
regressions, default macro gate; B89 mixed batch inputs and native vs legacy
finished+cleanup event gating, current/overlapping historical targets and
unverified submitted demotion, parent exact awaiting/unknown/ticket/
generation and duplicate no-op, target/job/outcome prior-response preservation,
stale/canceled/restarted Task no aggregate, wrong owner/foreign/batch
identity/expired ledger/terminal ACK, late batch/event/parent failure
rolls back all three ledgers, concurrent claim/finish once, expiry no
reacquire, bounded/malformed fixture holds. Verify physical rows and exact
side effects in isolated synthetic fixtures only. Actual credential/media
descriptor/start/process supervision, real provider/external receipt verification,
submitted or published qualified outcomes and Worker runtime remain held.
