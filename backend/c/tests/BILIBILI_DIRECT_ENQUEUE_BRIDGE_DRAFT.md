# B114 direct Bilibili enqueue bridge and cached review (source only)

Private base 3b059b57 combines B97 037ad887, B108 2f0ee2b3,
B103 1abf9c22 (private cherry-pick f5aa1fc3, identical stable patch),
B89 54ed1a01 (private cherry-pick 3b059b57, same five non-CMake blobs and
one identical CMake addition; stable patch differs only adjacent CMake
context). No Rust changes. Apply the dependencies in order, then this
independent patch. No build, test, PG, actual credential/model/media or
external posting, Worker, production or route activation took place.

## force=false publication approval

Original `rust/src/bilibili_publish_v1.rs::prepare` normalizes exact typed
ArchiveMeta, qualifies credentials, then passes the exact serialized typed
snapshot to `publish_review::ensure_approved`. Unlike public force=true
review, it does not select saved metadata, apply publish_meta normalization
again or impose task action visibility before original enqueue. The new
internal ensure function uses B97 canonical typed snapshot and validates
byte-exact reserialization (oversize/unsupported numeric shapes held).
Existing force=true handler still uses original visible task, eager saved
metadata and normalization paths; its NULL adapter HTTP behavior is unchanged.

Original review reads current normalized settings and full subtitle text,
constructs revision=3 fingerprint, and if disabled returns unchecked without
cache lookup or write. If enabled and non-force, read the existing
vr2_publish_reviews view; matching fingerprint returns saved result unless
review_mode=config_missing (retry), differing/missing uses actual fresh
blocked-word / missing-input / model calculation. Cache hit has no writes,
new timestamp or model usage. Cached rejection returns original conflict.
Additional conservative malformed matching cache hold refuses unqualified
stored object/decision or an approved record missing consistent original
approved column, checked timestamp, complete positive total=checked batches,
typed reason and bounded string risks (no broadened approval). Corrupt
oversize/Value/timestamp and incomplete unsupported historical cache are
separate holds, not invented negative or positive decisions.

The original snapshot fingerprint protects current metadata/settings/subtitle
against stale cached approvals. Fresh result follows B103: release DB read
transaction/locks before qualified transport, actual usage separate, original
durable review update after decision. Model-unavailable becomes config_missing
negative, local/unqualified/cancel holds do not fabricate result; ensure
returns conflict when enabled and not approved. No force or skip request.
Only internal real transport adapter may provide outcome; separate B103
compile gate is mandatory for non-NULL adapter. No approved cache/disabled
outcome authorizes media or DB changes by itself.

## Direct /bilibili/publish orchestration

Original `bilibili_publish_v1.rs::create/enqueue` (not task action or mixed):
B108 candidate from full raw original typed DTO (native/platform/force/mode,
B97 meta before typed media business checks, source-selected credential
fingerprint). Recheck candidate's exact locally derived immutable plan:
account/fingerprint consistent, implicit one-part vs explicit P1/P2 shape,
storage reference kind, matching original serialized parts/title and distinct
P2, no raw proof field. Feed same canonical typed snapshot to force=false
review. On success begin B89 original admission transaction using actual
candidate storage-root/account/parts/batch binding. B89 owns task license,
batch and target history, existing prior receipt, asset/P2 and legacy pin/
file/registry checks, original workflow/job/receipt and Python inbox lease.
No automatic parent, no task-action implicit batch or platform response
augmentation; pass task_action=false and parent=NULL. Commit only verified
success, otherwise rollback owned transaction and clear returned body.
Earlier original independent review/usage writes are not rolled back if
admission later fails, as Rust performs review before BEGIN.

Both bridge and standalone ensure are hard-disabled absent independently
reviewed numeric `VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE=1`; bridge
also requires B108 prepare gate and any non-NULL transport requires B103
transport gate before new DB/credential effects. None is set in repository
targets. Existing public HTTP route remains unchanged, no new alias or raw
ingress bypass. Actual Worker transfer/upload/edit/rotation replay remain
separate, no dispatch. This is source draft, not API promotion.

Later isolated actual qualification: exact typed vs task-action metadata
fingerprint, current subtitle/settings changes, disabled/no-write,
matching accepted and rejected cached replay and config_missing retry,
malformed/incomplete cache hold, fresh actual model ledger/accounting,
cancel/late failure; direct missing/owned explicit batches, default and
selected fingerprint, original prior receipt ordering, P1/P2/cover ownership
and rollback, review rejection no admission, review usage survives subsequent
admission failure. Compare full Rust/C HTTP and physical rows under approved
synthetic marker/DB fixtures only. B92 qualified transport and raw ingress
gate remain separate prerequisites to any live activation.
