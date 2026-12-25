# B128 claimed/started SAU Worker observed outcome source draft

Source-first from Rust sau_worker_native_v1.rs Work, claim, mark_started,
execute, Outcome, finalize/finish and sau_login_native_v1::ensure_not_logging_in.
Separate parent B106 a16ae47a; no modification to its existing before-start/
expiry/ACK or to B124 batch aggregation. New source/header only + default
OFF noninstallable EXCLUDE_FROM_ALL static target, no HTTP/Worker caller.
No build, tests, PG, credentials or media/account/platform provider, process
start/spawn/kill, upload, dispatch, or route/status changes were performed.

## Source stages

- B106 already claims exact native pending outbox/inbox/publish job with
  durable owner leases. New opaque claim proof is captured only within the
  same top-level transaction after actual three claim-row writes: exact
  task/account/job/event/platform/operation key/owner/restart generation,
  live leases, no prior started or external receipt, valid account, source
  license. Verify physical xmin low32 same transaction ID for all three
  ledgers. Store only SHA256 of actual DB meta JSONB text, account name and
  stored credential, plus finite nullable rotation and identity; never
  return raw credential or path. Caller must discard the opaque proof on
  failed/unknown claim commit. B106 integration call is still absent.
- Mark-start first checks committed exact claim in separate connection,
  then requires a separately qualified internal media descriptor and
  credential verifier bound to these digests (no callback implementation
  here, never raw user booleans). Original mark_started Task->Account
  ->Job->Event->Inbox row lock order, exact current task owner/source/
  generation/not stopped/canceled, account active/valid/platform/name/
  credential/rotation match via DB digests, native login fence, exact
  meta/owner/batch-null/operation and envelope, all three leases still
  valid through timeout+30s, no prior started/finished/external receipt.
  Write only publish_jobs.started_at and updated_at. Return marked proof
  only on commit success. Unknown marker commit never blindly retried or
  treated as permission to execute. DB locks never span verifier callback.
- No process launch/CLI/descriptor materialization here. Original Rust
  execute starts one bounded child after marker with stripped environment,
  umask/PDEATHSIG/process group/wait/cleanup and captures actual exit.
  Separate trusted adapter must own and supervise that exact process;
  new observer interface is terminal evidence only, does not execute,
  poll or start anything. It is never exposed as a raw input/HTTP DTO.
  Check exact current durable started ownership before callback, then
  recheck after Task->Account->Job->Event->Inbox locks. Observer must
  confirm actual cleanup; no unverified local cancellation/pending
  result becomes business receipt.
- Outcome mapping mirrors Rust: observed successful exit 0 is submitted
  with receipt_verified=false and original unverified message, not
  published/verified. Nonzero/signal after marker is unknown with code or
  null as applicable; timeout unknown/timed_out=true, spawn failure after
  marker unknown, interrupted unknown. No fabricated failure before start
  (B106 handles those). No refreshed credential writes: if an observer
  reports available refreshed credential proof, conservatively hold until
  exact original account rotation/secret compare-and-update is integrated.
  No secret/command output is logged or persisted here.
- In one original transaction exact old execution owner and durable start
  timestamp, three active ledgers, no external receipt, clear all leases,
  preserve previous_response/previous_result, record terminal status,
  event native_completed. No lease reacquire/retry. Original finalize may
  settle an elapsed but same still-owned lease; competing recovery locks
  the same Task and changes identities, then our stale completion fails.
  Old receipt can settle when task generation/owner/stopped canceled changed,
  but task update only for exact current Rust parent generation and never
  overwrites published/canceled. Submitted -> publishing with original
  SOCIAL_PUBLISH_UNVERIFIED; other post-start terminal outcomes remain
  publishing with SOCIAL_PUBLISH_UNKNOWN. Native batch claim/start was held in B128; B133 source extension
  adds exact observed-submitted/unknown aggregate, separately gated and
  not actually qualified. See SAU_OBSERVED_BATCH_DRAFT.md.

## Activation and holds

Both build target and every public effectful entry hard-off absent numeric
VR_ENABLE_QUALIFIED_SAU_OBSERVED_WORKER=1 from independently reviewed
build; no repository target defines it. B106 exact marker, distinct
network/mount namespaces and Unix PostgreSQL are required on every effect.
Actual exclusive owned DB/socket/container/private recursive mount/no-route
and proof chain supervisor remains mandatory. No provided callback in this
candidate can touch real credentials, media, provider or process: interfaces
specify future independently qualified internal adapter only, not a bypass.
Cryptographic digest equality, bounded finite rotation, same-xmin claim,
cleanup and no refreshed credentials are conservative source holds. No
body/path credential retrieval, CLI args, process-group or execution
implementation, no raw ingress alias, no status promotion.

Later actual isolated tests: claim proof same transaction/corrupt or stale
identity/commit uncertainty, current account name/secret/rotation/meta
change and login fence, task generation/owner, lease insufficient, wrong
start marker/expired current or replaced lease, observed success unverified,
nonzero/signal/timeout/spawn/interrupt, unconfirmed process ownership/cleanup
and refreshed credential hold, all three prior receipt ledgers/late rollback,
canceled/restarted parent no business overwrite, competing expiry no double
finalization. B124 batch aggregate extension and real actual Worker/source
adapter remain separately qualified; no live media/credential/provider runs.
