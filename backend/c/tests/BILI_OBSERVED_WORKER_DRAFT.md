# B137 — direct nonbatch native Bilibili observed Worker draft

Source-only; no build, test, private database, external access, credentials, media,
upload, publish, actual Worker, provider, route status or deployment performed.
Depends on B89 prepared direct admission, B97 typed metadata, B103/B108/B114
review/direct preparation, B118 parent admission, without activating those gates.

Original source comparison:
- `rust/src/bilibili_publish_v1.rs`: `mark_started`, `mark_confirmed`,
  `mark_uncertain` original publication intent and Python recovery inbox.
- `rust/src/bilibili.rs`: selected-account and publish lease, publish gate,
  UploadProgress, final typed metadata and observed submission receipt.
- `rust/src/bilibili_account_v1.rs`: publication_binding uses a separate
  cookie+csrf digest from the explicit account enqueue fingerprint.
- `rust/src/scheduler.rs`: original Publish success/failure, queue-error
  fingerprint, event and next cleanup operation, optional SRT outbox.
- `rust/src/bili_subtitles.rs::enqueue_locked`: global/local disable;
  no implicit disable or fake successful subtitle operation.

The isolated noninstallable draft target is opt-in and no repository target defines
the separate numeric macro VR_ENABLE_QUALIFIED_BILI_OBSERVED_WORKER=1.
Even an explicitly qualified private future executable must prove a private marker,
Unix postgres, distinct mount/network namespace and current durable ownership. The
repeat-error hook is separately gated before database access; existing callers
are unchanged. The only intended inputs are trusted internal proofs; there is no
HTTP route, external adapter, synthesized credential or result.

Capture locks task→workflow→stage→original publication→initial Python inbox;
requires exact running generation/lease, direct intent, nonbatch, selected account
fingerprint and bounded metadata/config digests. The preflight adapter must prove
actual selected credentials, review, media and creator admission, and return the
exact publication-binding digest (not raw credential); this adapter is not supplied.
After preflight, the durable start marker and original Python lease update require
current locks again. Progress is monotone and guarded. A later trusted observer of
that exact started operation may return only a bounded native confirmed receipt
with BV/parts/external identity and matching preflight binding, or an explicitly
sanitized uncertain error. Confirmed requires final typed metadata; the original
publication receipt and full stage result, scheduler event, next cleanup inbox
intent and cursor settle atomically. Nothing executes cleanup. Uncertain retains
original prior response/result, quarantines original publication and scheduler
stage/workflow, records repeat-error ledger, never recreates or retries submission.

Holds: all actual adapters/caller proof, automatic original intent registration,
batch aggregation, parallel/dubbing/append, default-enabled subtitle sync, actual
creator/UPOS upload retry/publish throttling and collection continuation, historic
receipt without metadata, duplicate/noncanonical receipt variants, arbitrary
numeric serialization and time/lease/commit uncertainty, future typed error
redaction and differential coverage. Actual adapter must never return raw provider
response, credentials or user-fabricated receipt; no current caller exists.
The entire Worker and HTTP migration status remains unchanged.
