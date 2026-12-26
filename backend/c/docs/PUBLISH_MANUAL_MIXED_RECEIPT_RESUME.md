# Manual social publication: exact durable mixed-batch replay

Base integrated 0e51aab6. Selected source carry-forward f383058a and
additional account receipt binding / struct sequence coverage. This is a
real reachable existing durable-receipt subpath, not a new publisher or
a claim of fresh manual/all-platform admission.

## Rust behavior compared

- `task_manual.rs::{PublishPayload,manual_publish}`: typed body and task
  visibility, non-Bilibili dispatch to `social_publish::manual`.
- `social_publish.rs::{SocialPayload,validate,manual,PublishAllRequest,
  mixed_enabled,mixed_publish,admit_batch,mixed_receipt,publish_all}`.
  Original manual single SAU validates explicit UUID/account/metadata
  and options, denies review bypass/force/Bili parts/mode; under the
  three explicit native-only/mixed/SAU flags it projects one platform,
  canonical account UUID, exact metadata/options and video/cover options
  to PublishAllRequest. Mixed receipt hashes the canonical typed request
  exactly, locks matching Rust task and actual mixed batch, compares the
  durable fingerprint and expected target keys with stored jobs, returns
  original job + batch ID. Replay precedes storage/account review or
  fresh license/status checks, works after retention/cancellation, and
  does not create another intent or send anything to a publisher.
- `bilibili_batch_reconcile_v1::{target_key,keys}`: exact expected target
  key semantics, unique target keys, 1..64; Rust receipt state counts are
  based on actual stored terminal/external IDs and uncertain error rows.
- Fresh mixed admission separately requires original shared media,
  ffprobe, P1/P2 video parts/metadata, review/account and exact task/
  workflow lease/ownership/receipt/fingerprint admission transaction.
  It remains held in this lane. No fake ready-to-publish job created.

## New actual source behavior

The existing normal POST /tasks/{task_id}/actions/publish Worker now
owns the real response for the qualified single-target mixed fast replay.
After canonical request fingerprint and actual durable target/job
validation, the shared publish_all path commits its actual task/batch
lock transaction and checks success before the response can be exposed.
Unknown commit/delivery/cancellation never fabricates a receipt or
automatically invokes a new publication. If no existing exact batch
exists, fresh admission is still 501; fingerprint mismatch is 409.
Authentication/MIME/task visibility remain the original outer boundary.

The replay rejects unsupported numeric/RawValue/oversized/deep
fingerprint or opaque response projections before serialization; only
qualified original response values are returned. SQL validates UTF-8,
bound expected targets and response payloads. Manual result additionally
must bind its actual returned platform and account to the original
canonical manual request, with actual UUID batch/job identifiers; even
a consistently corrupted expected-target/job account pair cannot be
presented as the requested account's receipt. Conservative holds may
differ from original behavior for malformed historical rows, not a
normal Rust admitted receipt.

Typed positional PublishPayload sequences now allow omission of the
three trailing default fields (platform_options/skip_review/force_retry);
first seven declaration positions remain explicit. Overlong valid
prefix sequence becomes syntax rejection, wrong typed fields remain
typed rejection. No changes to Bilibili single admission, worker,
external publication, media supervisor or normal production deployment.

## Deferred fixture source

Existing `tests/publish_all_guard_differential.py --fixture-netns`
with original guarded private PostgreSQL and Rust/C traced API instances:
single SAU receipt (submitting/unknown/published), canonical UUID forms,
null/default options, positional/default/invalid-length requests,
mixed P1/P2 durable replay with exact changed-second-part fingerprint
rejection, concurrent replay, account identity corruption C-only hold,
owner change, missing receipt and no-write snapshots containing task,
workflows, batch, job, operation and usage rows. Supposedly eligible
fresh request never invoked in Rust and remains held in C.
Prior mixed opaque request/response validation tests retained. Exact
receipt content comes from synthetic persisted DB rows in the fixture,
not generated provider success. Static diff and Python AST checked;
no compilation, DB fixture execution, model, media/publisher activity,
deployment or contract/inventory promotion during this source wave.
