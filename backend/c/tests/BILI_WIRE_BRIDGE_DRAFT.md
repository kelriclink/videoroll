# B156 original direct Bilibili observed wire integration — source-only

Explicit dependencies B137 `6feee59c` + B145 `5954c803` (combined parent
`d0388339`: B145 three runtime/header/doc blobs exact, same CMake additions).
B89/B97/B103/B108/B114/B118 are ancestral. This adds opt-in noninstallable
source library only. All three separate numeric macros remain absent; independent registry authority deliberately hard-false in both new bridge and credential sink even if macros enabled, and no
request/Worker production caller or route change. No real DB/media/probe,
credential lookup, creator/provider/upload/post, build/test/PG/push/status.

Original source comparisons: rust/src/bilibili.rs archive_spec, publish,
publish_gate/publish_lease/UploadProgress, archive_payload, BilibiliClient upload/
submit_once; rust/src/bilibili_account_v1.rs selected_publication_credentials
and publication_binding; rust/src/bili_activity.rs verify_remote/auto_select;
rust/src/bili_collection.rs intent; rust/src/bilibili_publish_v1.rs mark_started,
mark_confirmed/uncertain and scheduler success/failure (B137).

- Private selected/default canonical resolver reuse, existing B108 public
  fingerprint-only entry unchanged (NULL sink). New internal synchronous
  borrowed consumer independently hard-off/private marker and mount/net scope,
  exact selected account rotation-bound cookie fingerprint checked before
  any use; never fallback on selected failure. Compute original binding SHA256
  from big-endian cookie length + cookie + csrf. No raw credential result or
  public header; only B145 short-lived local credential callback buffers and
  B156 digest comparisons, repeated before each wire stage. Existing secret
  buffers wiped. Typed metadata/payload/receipt tree rejects forbidden keys
  and actual selected credential substrings/components. Arbitrary unknown
  value-level secret classes and allocator wipe require additional independent
  qualification before activation.
- Capture B137 actual current direct claim, exact configuration/metadata digest,
  platform flag, task/original stage/job/Python inbox/lease/operation ownership
  and subtitle-disabled proof. Strict direct one/two part recognized v2 category + exact canonical same-task UUID + nonempty leaf before any descriptor access; ambiguous or unsupported spellings and foreign owner held; storage keys
  and exact role, latest raw/SRT and succeeded P2 run, no parallel or append.
  Live registry/object/ref identity required, actual anchored no-follow FD,
  streamed SHA256/size and immutable fd identity; trusted exact fd probe
  required before any send. Revalidate live ownership/currentness and dual source
  before transport. Existing force=false review called with NULL adapter
  (qualified disabled/cache only, no fake review). Trusted creator verifier
  must bind exact selected credentials and typed meta; its concrete adapter
  and actual FD probe absent. No external effect in this draft.
- Direct explicit meta mode, no cover upload, AI activity disabled (manual
  original IDs verified by creator callback), non-Youtube task only
  (original Youtube collection intent not silently omitted). Other branches
  held before marker. Original upload/submit admission keys/DB advisory lock,
  pending-count interval/env defaults and cap, immediate slot reservation,
  bounded wait outside transaction; lease/current proof before/after slot.
  Total bridge budget checks at boundaries, B145 per-call deadlines; hard
  aggregate cancellation/heartbeat within blocking callbacks and wire remains
  activation qualification. Marker committed by B137 before actual wire stage;
  no retry of marker ambiguity, init ambiguity or submission.
- Actual B145 multipart stages and progress via B137, aggregate bytes as
  original. Build exact original archive payload from normalized typed meta
  and actual upload receipts (CSRF injected only by B145). Actual returned
  core confirmed BV/aid/parts only reconstructed with original disabled/manual
  activity and meta-type/tag diagnostics, submitted meta/binding; never copies
  raw platform response. One-use observer retrieves stored result only; B137
  marks original publication/Python inbox and task/stage/workflow cleanup,
  or unknown with fixed sanitized error and no retry.
- Distinct return values HELD, CONFIRMED_SETTLED, UNKNOWN_SETTLED and
  UNKNOWN_RETAINED (including marker attempt/commit ambiguity/canceled or
  expired ownership) ensure a settled unknown is not publication success. A
  returned external confirmed BV with unsuccessful local settlement retains the
  original durable start marker for explicit platform/ledger reconciliation;
  never reissues upload or submit, and does not claim durable receipt storage.

Still held: actual unminted independent registry capability, creator/probe/worker actors, trusted call chain and credential
consumer/redaction review, actual provider review when required, default mode
AI/recommend/prediction, cover upload, Youtube collection metadata, activity
enabled selection, legacy storage alias/pin, parallel multi-handle and P2
append/batch/automatic registration, exact retryable description rejection,
typed locale/serialization/Chrono edge cases, rate-limit cooldown classification
after attempted wire (never replay), actual aggregate deadline control, full
offline/runtime differential and separately authorized production qualification.
