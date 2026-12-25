# B118 automatic prepared publication parent lease (source only)

Private base 98efba3d (B114 combined B97/B108/B103/B89 chain). Patch
changes B89 prepared admission source/header plus this note. It does
not require B114 runtime calls. No actual build, tests, database, media,
account/model/provider/network, Worker, upload, dispatch, or status change.

## Source mapping

Original rust/src/social_publish.rs::admit_batch accepts trusted
domain::WorkItem only on automatic / explicit after_render callers.
Unlike manual mixed admission, automatic may have one Bili target; it
does not use the manual fast replay or locked replay shortcut. Original
target preflight, shared media, metadata options/accounts and review are
upstream and must already be qualified, never accepted from a raw request.
The new internal automatic entry is hard-off unless numeric
VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION=1 in an independently reviewed
build (none in current targets). Existing public caller-owned Bilibili tx
still rejects all non-NULL parent UUID strings; manual mixed wrapper
continues to pass no parent. Only the private automatic mixed transaction
can convey its own locked proof, tied to exact transaction pointer.

Transaction order (original Task then parent workflow then job):
- Task Rust owner/license row locked and ready status exactly checked.
  Typed WorkItem has canonical task/workflow/job/lease UUIDs, matching
  task, publish stage and i32 generation. Lock exact workflow (task,
  generation, current_stage=publish), exact running job (workflow/task/
  stage, exact lease token and lease_until>now()). Require workflow running
  and matching job; wrong/stale lease returns conflict. Additional
  conservative job generation (later settlement needs it), finite
  timestamp and wall-clock lease checks reject slow/corrupt stale proof.
  No caller-supplied boolean authorizes an exclusion.
- Only after lock+current proof, original occupied check excludes only
  exact verified parent workflow and job, never existing target jobs,
  batches or social intents. No historical fast replay for automatic.
  Existing manual occupied SQL remains unchanged.
- One original batch, expected targets/platform order and fingerprint;
  request auto_parent contains only workflow_id/job_id/generation, never
  lease token. Bilibili inner admission private core sees locked proof
  and revalidates current parent before Rust parent workflow busy
  exclusions; every other workflow/job and prior receipt/batch/asset/lease
  guard remains. Public non-NULL parent call still held.
- B89 shared asset/pin/file, P2, actual original Bili and social job/outbox/
  inbox rows, final task publishing update. No Worker or dispatch.
- Original admit_batch and Scheduler::event: in same transaction reprove
  current exact parent, set only that claimed job awaiting,
  external_ticket=native-batch:<batch>, clear lease token and deadline,
  updated_at now, exact one affected row. Insert one workflow_events
  job.awaiting with only ticket details, new event UUID, same workflow/job.
  Workflow remains running/current publish; no premature completion.
  Existing scheduler transition recognizes matching native-batch awaiting
  acknowledgement; final receipt comes from durable rows, not fabricated.
  Final failure/cancel/expired lease/event insert/receipt/commit failure
  rolls back all intent, pin, task, batch, event and parent transition rows,
  and returns no success. Lease identity copied locally and cleared after.

Wall-clock recheck and finite+job-generation requirements are conservative
holds beyond Rust's initial transaction-now lease comparison; do not report
those exceptional branches as exact parity. No lease token enters request,
event, response or logs. Existing manual auto_parent:null, task-action
admission, independent direct B114, occupancy and receipt remain unchanged.

## Remaining boundaries

Automatic caller must derive actual profile/target configuration and exact
canonical PublishAllRequest digest, current completed render/subtitle/raw
receipt and pinned object provenance, latest source metadata/cover/author/
P1/P2 and title/tag policy, review and account/credential/ffprobe preflight.
Original explicit_after_render checks this generation's render receipt,
original raw digest, remote execution/asset digest or local render SHA/size
and workflow object ref; not implemented by this parent continuation.
Original automatic or after_render caller derives native-batch ticket from
returned receipt; no automatic caller or scheduler handoff added here.
No claim of end-to-end automatic route completion. Parent settlement from
actual original target receipts and unknown/timeout reconciliation are
separate downstream qualification.

Future exact isolated synthetic tests: one Bili / one social / mixed valid
parent, foreign task/stage/job/workflow/generation, missing/expired/wrong
token/infinite and expired-during-lock/late work hold, workflow paused,
not-ready/unknown license, other job in same workflow and other workflow
occupied, existing batch no automatic replay; target rollback, late
awaiting update/event/receipt injected rollback, commit failure, concurrent
same WorkItem one admission and second lease-lost no duplicate, complete
row ledger and exact ticket/state/error/parent JSON/event no secret.
Verify manual regression and direct parent UUID rejection. No live effects.
