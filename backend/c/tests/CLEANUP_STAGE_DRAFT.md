# Native Cleanup WorkItem source draft

Compared Rust `executor.rs::execute Stage::Cleanup`, `publish.rs::has_confirmed_result`,
`operations_v1.rs::published_retention`, `settings.rs::effective`,
`storage.rs::schedule_terminal_release_checked / release_key_owned / original_generated_key / task_asset_key`,
`bilibili_batch_reconcile_v1.rs::current_batches / keys / target_key` and
`scheduler.rs::transition / settle_locked`. No physical GC, unlink,
directory open, network, credential or provider access.

Native owner gate is constant false before even argument inspection. Exact
already-claimed WorkItem (task/workflow/job/lease/generation), canonical IDs,
parent->workflow->job locks and current generation/lease checks. Batch-linked
standalone Cleanup skips; otherwise prior proven publish result requires
confirmed true and first-present bvid or external_id string length 6..200
bytes; no receipt or zero/default retention skips with original reason,
positive original signed-int TTL clamp 3650 days schedules only database
references and four workdir deadlines. Published current batch rule includes
every latest target, exact platform/account/default and duplicate validation,
empty historical batch ignored, 24h protection, typed bounds. Original active
media/other-flow/P2/social/publication/dubbing fences and terminal parent
checked. Owned original writer keys require original immutable registry and
task metadata; task-bound recognized v2 namespaces only. Unknown keys are
retained. Recheck exact writer ledger after locking the object and
immediately before reference deletion; a changed proof rolls back the whole
release. Reference deletions and deadline extension verify exact affected
rows and reread, no deleting object/workdir overridden, no file removal.
Storage event, job completion result, terminal flow and two events committed
atomically under same WorkItem lease; final exact job/flow/event proof.
Rust executes release in a separate transaction before settlement; this
deliberate stronger atomic local hold avoids false completion and partial
release, is not exact in exceptional cross-transaction races. Unknown commit
has distinct output and cannot be silently retried; prior output preserved.

Held: no qualified native owner or scheduler dispatch, no fresh claims,
no build/actual/test; raw/HTTP/status unchanged. Unknown v2 namespace or
noncanonical original UUID names conservatively retained, deleting state
held, finite row/key/batch counts and 1s per-statement/250ms lock timeout.
Malformed stored whole serde JSON/numeric/depth, extreme Chrono timestamps,
unordered duplicate succeeded publish receipts and noncompliant cross-task
writers need independently reviewed actual qualification before enabling.
Owner cancellation is checked at boundaries; no claim of absolute wall
clock timeout of synchronous libpq. Actual future test must isolate DB and
compare batch skip, exact positive/negative receipt, zero TTL, current batch
24h, invalid/duplicate targets, each active/protection fence, owned/unowned
references, holds and multiple owners, workdir conflict, rollback/trigger
suppression, lease change and unknown commit; no physical media or GC.
