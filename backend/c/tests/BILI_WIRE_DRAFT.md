# B145 native Bilibili wire controller — source only

This opt-in noninstallable library is not attached to Worker/HTTP or any installed
binary. VR_ENABLE_QUALIFIED_BILI_WIRE_DRAFT=1 is absent from all repository
targets; every public entry and wire call fails closed without it. No build/test,
network request, credential lookup, media open/read, upload, edit, publish, actual
Worker or provider access occurred in this source-only migration.

Source: rust/src/bilibili.rs (BilibiliClient::new, preupload, upos_target, init_upos,
upload_part, upload_parts, upload, read_json, ensure_ok, submit_once,
NativeP2Client::owner/edit, archive_payload, append_p2_payload, upload_parallelism,
rate_limited_payload); rust/src/bilibili_account_v1.rs selected/confirmed credentials.

- Real dormant libcurl method/query/header/body control for fixed official member
  preupload, owner GET, add/v3 and edit, using 45s member/180s UPOS deadlines,
  TLS HTTPS only, no redirects/proxy, verified peer/host and existing public
  socket-address policy. Member cookies/Origin/Referer never reach CDN;
  UPOS uses only x-upos-auth and official suffix with 443, conservative URI
  grammar, no arbitrary path/origin/loopback override.
- Original preupload/init fields, total/part size, 80GiB/64MiB/25000 bounds,
  exact original effective-worker arithmetic; only effective single-worker mode
  is qualified in source. Parallel modes hold before init, not silently reduced.
  Pinned caller-owned regular FD is checked dev/inode/size/mtime/ctime before
  each bounded pread/retry; no path open. External operator must independently
  verify immutable/content-addressed object and ownership. Exact ordered part
  geometry, four retry attempts only for original retryable statuses/qualified
  curl errors, 250ms exponential delay, immediate 429, ETag or MD5 fallback,
  actual count/bytes and multipart complete receipt. No retry of init/final POST. Once init is attempted, every later non-success (including rate limit, failed progress, lost ownership, file mutation, or held completion) is outward UNCERTAIN; never starts another session.
- Read-only trusted operator must revalidate exact durable marker/lease/current
  selected credential binding and upload/submit gate before each stage; actual
  credential resolver and proof are intentionally absent. No caller-supplied
  HTTP input can install operator. No real credentials used. Local explicit
  buffers and headers/query/body wiped; upstream JSON/curl internal allocator
  and typed credential-free allowlist remain activation qualifications.
- Fixed create/append wire receives only independently prepared current typed
  payload and exact actual upload/owner proofs (no existing synthetic payload
  fixture reused as live helper). Injects separately resolved actual canonical
  lowerhex CSRF into query and body, original timestamp key, one application-level POST attempt only, fresh HTTP/1.1 connection, no redirect/connection reuse; actual libcurl internal retries/replay qualification required before activation. All non-success after attempt outward UNCERTAIN, even explicit rejection/rate, until trusted reconciliation.
  Qualified create success requires actual code0, BV and typed aid/null,
  projects only core receipt; original workflow final metadata/activity/type
  and selected binding must be attached by trusted observer B137. Edit code0
  acknowledgment is NOT verified append completion; exact subsequent owner
  confirmation and durable settlement required. Owner projection limited to
  fields consumed by original append payload, identity matches exact aid.
- Responses capped, duplicate/invalid JSON held, fixed outcome categories only;
  no upstream error text/secret URL returned. Confirmed rate limit distinct before irreversible attempts; after attempted init/create/edit all non-success is uncertain. Original specific description
  rejection repair and submit retry policy held, never retry on ambiguous POST.

Remaining holds: actual trusted operator and credentials, independently typed value-level credential-free proof and observer redaction, total operation-wide elapsed/deadline (only per-call deadlines/retry count currently), actual libcurl transport-level no-replay proof, IP/DNS and curl memory/
allocator audit, current gate/mark-start/progress/observer/receipt integration,
typed full body from actual metadata/parts and creator owner proof, post-edit
confirmation, parallel multi-handle upload, cover/type/activity/subtitle/collection
stages, exact HTTP error/retry/description classification and tests. No production
activation/route inventory promotion. Source-only draft, not qualified live wire.
