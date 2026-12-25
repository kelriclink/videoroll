# B89 durable prepared publish admission draft (not verified)

Private source migration from `rust/src/task_manual.rs::PublishPayload/manual_publish`
through `bilibili_publish_v1.rs::Request/prepare/enqueue_prepared`,
`social_publish.rs::SocialPayload/validate/manual/digest/visible/admit_batch/mixed_receipt/publish_all`,
`storage.rs::task_asset_key/verify_original_read`,
`bilibili_batch_reconcile_v1.rs::target_key/keys`,
`sau_login_native_v1.rs::ensure_not_logging_in`,
and `sau_worker_native_v1.rs::enqueue`. The original
`manual_publish_admission_driver.c` fixed prototype was read but is not linked
or generalized as a fixture bypass. Existing HTTP guard/response wiring and
route inventory remain partial. This is source-only, no compile, database,
HTTP, Worker or platform run performed for this candidate.

## Prepared continuation

`publish_prepared_admission.c/.h` contains an internal typed boundary (not
request DTO), linked in the C service library but with no HTTP caller:
- Bilibili standalone wraps the caller-owned transaction core. Original Task
  lock/license, optional batch ownership/target keys, prior active/unknown/
  published receipt precedence, mixed/other-batch/terminal/active-stage
  fences, media ownership and P2 succeeded proof, historical original-layout
  pin/reference/retention, one-target original batch, generated workflow/stage,
  original publish job and Python-recovery lease/inbox are in one transaction.
  Existing replay returns receipt; new task action adds platform to response.
  Bili prepared batch continuation never commits the caller transaction.
  Any non-NULL parent workflow is rejected; no busy-fence exclusion exists.
- Legacy nonmixed SAU intent: exact Task owner lock, original-layout proof,
  mixed owner refusal, task/platform/account advisory fence, fingerprint
  replay (drop provisional pins), distinct-intent conflict, durable native
  operation and video/cover refs. No new PublishJob/batch is fabricated.
- Mixed manual batch: exact existing triple opt-in, ready licensed Rust Task
  locked, fingerprint replay via existing bounded original mixed receipt
  projection, occupied-history/workflow fence, one original batch with typed
  expected targets and `auto_parent:null`, Bili prepared transaction first,
  shared asset/registry/file recheck, social account lock/check state and login
  fence, original social jobs plus native-pending outbox and operation inbox,
  final parent status and actual durable receipt in same transaction. No
  delivery/claim/dispatch. Automatic parent and lease branch not included.
- Nonmixed publish_all continuation processes distinct prepared social
  targets independently in original order, preserves results and errors for
  failed/unknown receipts, and computes exact acceptance/published counters.
  Earlier successful target transactions are not rolled back on a later
  target failure. Preparation errors are trusted upstream evidence, not
  untrusted HTTP values.

Input limits and typed UUID/fingerprint checks are explicit safety holds.
Corrupt/oversized stored JSON, near-f64 numbers, unsupported timestamps and
large history are conservatively held; canonical ordinary cases still need
actual Rust/C HTTP and database differential. Original file verification uses
anchored no-follow storage API and streamed hash only for legacy input; this
source draft did not read any media or credential bytes.

## Still required before HTTP wiring

The actual preparation is not supplied by this draft. Bili must fully qualify
normalization into exact typed ArchiveMeta, selected/default credentials and
rotation-bound fingerprint, saved/meta review approval and original
bilingual metadata; no fake credential, preverified flag from a request,
synthetic approval or review bypass. SAU must qualify original shared media
root, scoped v2 asset and physical regular-file evidence, live account check
and review/ffprobe preflight, exact canonical
fingerprint and current asset selection. Mixed must qualify each target's
options/metadata/account and all direct preflight checks in source order,
including input fingerprint and existing fast replay. Automatic parent
workflow/lease/awaiting event branch is separately held; a prepared caller
cannot exclude a purported parent from existing ownership fences. Do not wire dormant
functions with raw request strings or activate aliases, Worker startup,
credential/provider/browser/ffprobe execution, actual upload/edit, live
account-check or outbox dispatch during qualification.

Later private test plan: exact Rust/C prepared synthetic fixtures for
existing and new default/explicit Bili, batch ownership and target order,
legacy pin and rollback, P1/P2 distinct proof, terminal/history/fence
precedence, operation/lease and response null/empty projection; standalone
SAU new/replay/different fingerprint/ref rollback; mixed social-only/P1+SAU
atomic batch, login and account checks, same-fingerprint replay/conflict,
late outbox/inbox failure rollback, duplicate target and concurrent admission;
nonmixed partial results and unknown/failed receipt counts. Verify full
physical rows, exact HTTP after preparation migration, isolated PG/Unix
socket and no external execution. No status promotion before review and
actual acceptance. Raw ingress/full contract remains separately held.
