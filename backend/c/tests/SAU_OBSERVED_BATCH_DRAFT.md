# B133 original observed SAU native batch receipt continuation

Explicit combined parent bf4b3426 = B124 b40ddd46 (itself B106+B89)
plus exact B128 12cc7f1e stable patch. Source-only, no build/test/PG,
real account/credential/media/process/provider/Worker/dispatch, no
route/inventory/production changes. Separate from B118 automatic
parent admission. Existing B80 cancellation reconcile and B124
before-start/expiry paths remain source-equivalent; old exported B124
wrapper supplies no started_at, keeps original failed/unknown only.

## Exact observed Worker batch identity and receipt

From Rust sau_worker_native_v1.rs claim/mark_started/execute/finalize,
after original B124 batch claim, B128 opaque proof now permits canonical
nonempty batch only when its separate batch fixture gate is enabled.
Receipt source uses exact nullable original batch identity at claim-capture
(all three rows written by that same transaction), committed visibility,
locked mark-start, observer preflight and final three-ledger update.
Batch ownership is checked before marker. Existing no-account/foreign/
missing/stale proof, mismatched metadata/name/credential digest/rotation,
license/task state/generation/login/remaining lease and exact native
owner fencing remain. No change to external process/callback capability:
actual trusted observer and descriptor verifier are still absent, and
B106 claim capture caller remains integration work. No artificial process
exit or result read from raw request. No refreshed credential handling
introduced.

When original actual terminal observer confirms cleanup:
- observed exit 0 => publish_jobs.state='submitted', response_json has
  runtime rust, driver sau, returncode integer 0, timed_out false,
  started true, receipt_verified false and original unverified message.
  Never "published"/verified; no external_id/url/aid/bvid fabricated.
- nonzero/signaled exit, timeout, spawn failure after start, interrupted
  => unknown, exact original message/code/timeout fields. Credential
  refresh or unqualified cleanup remains hold, not a made-up result.
- Same Task/account/job/event/inbox locks and exact owner+durable
  started timestamp, no external receipt, three exact terminal updates
  preserve previous response/result, clear leases and complete event.
  Stale parent generation/owner/stopped/canceled skips original business
  aggregate but old owned receipt settles, as Rust.

New B124 observed aggregate entry takes exact nonempty generation and
actual B128 durable started timestamp, marker, task/batch/job/event IDs.
Before any aggregation, repeat fixture gate + private network/mount +
Unix database marker and exact same top-level xmin on all three physical
terminal rows. Require matching started_at and finite timestamp,
typed observed receipt result as above (precise message and exit class),
no external receipt, terminal inbox/result and event identity, cleared
leases, current Rust parent generation. Not an externally supplied
terminal status/receipt flag. Existing B124 null-started-time wrapper
still allows only failed/unknown and cannot be used for submitted.
Two separate compile gates required for observed batch; neither is defined
in any repository target. Direct B128 static executable/worker not wired.

## Original aggregate semantics

Reuse B80/B124 native_events switch from immutable batch runtime:
rust-mixed-v1 or rust-auto-bilibili-v1 may admit native_pending DB
finished/cleanup records, other runtime has no native or Python dispatch.
Original latest target evaluation demotes Rust submitted with
receipt_verified=false and empty external_id/url to unknown. Thus exact
post-start success of SAU CLI is durable submitted but unverified batch
target failure, not published or succeeded. Other truly verified original
target receipts remain authoritative. Per-platform/account newest
currentness, outcomes fallback, Task aggregate, native pending retention
and matching auto_parent workflow/job/generation/ticket transitions are
unchanged. If this is an active current batch and all verified success
conditions fail, no cleanup. Matching automatic parent unknown/succeeded
transition follows the actual batch state, never an invented success.
Late aggregate/event/parent/commit failure rolls back observed third-party
receipt DB changes together, no automatic retry/dispatch; real provider
process not run here.

B124 synthetic bounds, xmin top-level transaction requirement, finite
timestamps and B128 cleanup/credential-refresh holds remain. Later actual
isolated cases: original B124 before/expiry and B128 standalone regressions,
both macro gate independent and marker, batch identity/loan/metadata/stale
lease, observed exit0 submitted-unverified demotion (all failed vs
partial vs active), other verified targets and currentness, observed
unknown categories/code types, wrong started timestamp/generation/receipt,
forged verified receipt rejected, same-xmin and terminal ACK duplicate
no-op, original auto_parent ticket and no false success, late rollback
all three ledgers+batch+parent/outbox, competing expiry. No live provider
or account credentials, uploads, model/Worker execution.
