# B221 Native V2 workflow resume draft

Source migration only. No execution, route registration, authority minting,
build, service startup, schema/config change, or interface-count promotion.

## Source comparison

- `rust/src/api.rs::resume_workflow` is protected by the V2 authorization
  layer, takes Path&lt;Uuid&gt;, and ignores the request body.
- `rust/src/scheduler.rs::resume` peeks task_id via the native workflow view,
  returns 404 if absent, locks the task FOR UPDATE, rejects CANCELED with
  409, updates only a paused workflow, requires exactly one affected row,
  then inserts `workflow.resumed` with null job_id and empty JSON.
- The workflow compatibility view is updatable, constrained to rust-v2
  in migration 20261123000022; migration 20261123000029 renames the event
  table. No direct physical-table rewrite is necessary.
- Rust commits before Scheduler::workflow reads the actual nine-field
  WorkflowInfo (domain.rs). Reuse the existing dormant detail read core
  and preserve its bounds/typed timestamp holds.
- `src/web/src/pages/RustV2Page.tsx::JobTimeline` sends the POST without a
  JSON body, then refreshes. It must not be routed to legacy task resume.
- Existing `task_control.c` includes legacy per-task stop/resume and the
  native YouDub pause/cancel adapter, but no native workflow-resume event.
  Their broader ledger transitions are not needed or reused here.

## Deferred validation matrix

Exact isolated PostgreSQL/HTTP and Rust/C comparisons remain pending:
absent workflow 404; stopped task 409 even if workflow not paused;
running/succeeded/failed/unknown/canceled Rust 409 (C conservatively holds
zero-affected without rollback acknowledgment); paused healthy task 200;
task fetch absence/corruption 500; event insertion error requests rollback but retains unknown write outcome;
duplicate concurrent resume allows one update/event; acknowledged commit
then read miss/error is retained; commit acknowledgment failure unknown,
no replay or success. Verify all non-target job/lease/task/remote ledgers,
event fields, transaction order, native-vs-legacy isolation, postcommit
concurrent projection, UUID extractor/error envelope and genuine auth.

Dormant owner cannot be obtained by callers. A one-use request is bound to
the DB, exact normalized workflow UUID, and cancellation flag, plus private
Unix-socket PostgreSQL system/marker/sole-client identity. This is synthetic
authority only. Pre-write snapshot proves all non-state/non-updated_at physical
workflow fields unchanged, original task status and matching event UUID/details
inside the mutation transaction. After update dispatch, void rollback cannot
prove no effect, including zero affected; retain exact workflow/task/event IDs
and snapshot, do not replay. Commit ACK retained across readback/cancel holds.
Existing detail read is fenced before and after under private identity. Existing typed reader may
hold unqualified bounds (503, distinct from exact Rust HTTP parity). No
HTTP extractor, policy or route activation is claimed.
