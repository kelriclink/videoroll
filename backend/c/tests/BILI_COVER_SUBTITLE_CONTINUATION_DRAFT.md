# B162 Bilibili cover wire and native subtitle continuation — source only

Dependency B145 `5954c803` (actual dormant fixed wire). No build/test, actual
DB, credential lookup, media file read, provider, upload, subtitle, Worker,
dispatch, production, status or push occurred. No current caller. Independent
numeric macros VR_ENABLE_QUALIFIED_BILI_COVER_WIRE=1 and
VR_ENABLE_QUALIFIED_BILI_SUBTITLE_CONTINUATION=1 absent from every target.
Both additionally require independent registry authority, deliberately hard-false even if macros enabled; cover needs B145 wire gate; subtitle controller is opt-in
noninstallable with private Unix postgres marker and distinct mount/net.

Original comparison rust/src/bilibili.rs BilibiliClient::upload_cover:
1..8MiB exact owned immutable pinned FD, original JPEG/PNG/WebP signature,
standard base64 and `data:<mime>;base64,`, fixed official member cover/up
timestamp query and URL-encoded csrf/cover body, fixed credential operator
and TLS/no proxy/redirect/public-address guard inherited B145. Existing wire
call sites unchanged through internal wrapper. Actual typed code0 HTTPS
cover URL restricted further to qualified official image hosts/no query or
credential URL; never synthesizes URL. Once POST attempted every non-success
is outward uncertain, never replay. No integration with B156 cover-disabled
branch yet; source-only adapter and future actual credential/FD/proof required.

Original rust/src/scheduler.rs::settle_locked optional savepoint,
rust/src/bili_subtitles.rs::enqueue_locked, retain_timeline and run_claimed:
- Enqueue helper receives existing same transaction with original Task→workflow→stage→publish→inbox locks, before original stage
  success/cleanup. Derives actual original confirmed publication and Python
  inbox receipt (same current tx xmin proof), exact Rust task/workflow/lease/
  stage/direct nonbatch receipt and actual positive aid/BV/1..2 parts; accepts
  no raw request or caller-supplied receipt. Environment false/0 and
  global/per-job setting, current subtitle no-speech, pinned current SRT
  preference, exact task/live registry owner key; no SRT no enqueue. Original
  pending 120 seconds / reference7 days, original inbox physical columns,
  SRT + existing owned live segments timeline refs with original owner/role.
  Optional savepoint rolls back only optional work on failure, returns
  deferred without false publication status. No commit; caller must decide
  original enclosing transaction. A savepoint failure is HELD, not pretend
  publication success. No standalone recovery for already committed stage.
- Per-track controller accepts an already claimed exact native lease, both original config enable flags and fixed official API origin,
  not global claim/discovery. Requires exact succeeded Rust publish receipt
  (incl original account/binding), original published direct nonbatch ledger,
  current expected parts, no unsettled/late P2, actual live task-owned SRT
  source/timeline SHA and refs/size/integrity. Trusted exclusive actor and
  current selected binding/actual owner CID mapping/generated track verifier
  callbacks required, no supplied adapter. Original P2 English skip,
  exact submitted token and legacy Chinese receipt skip, changed content
  prefix hold; renew current lease/source SHA before actual preparatory upload.
  Current proof and exact owner/CID/track rechecked before upload and after
  durable marker before one preSave; location must be qualified actual safe
  subtitle object path, no raw upstream error or credentials. If preparatory
  upload fails before marker and still exact owner, original retry delay/max8
  failure + ref release. Marker same original submitting inflight CID/lang/
  checksum and lease in transaction; after marker attempt no retry even
  commit ambiguity. Actual preSave code0 acknowledges one track (state running,
  submitted JSON), ambiguous/failure quarantines unknown, not final submitted/
  published. Loss of lease/commit/actor remains UNKNOWN_RETAINED.
- Independent unminted registry authorities, all actual proof/adapters, credential selection, immutable source bytes/
  structured timeline and language serialization verification, actual SRT
  multipart/preSave transport, standalone claim/recovery, full all-track
  completion/release, expiry/reconcile, B137 savepoint integration, B156 cover
  integration, append/batch, and actual differential tests remain held.
  This source-only partial controller does not mark any API/Worker complete.
