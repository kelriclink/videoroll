# B108 direct Bilibili request and credential qualification (source only)

Explicit parent B97 037ad887 (typed ArchiveMeta and fingerprint); for later
integration apply B97 before this patch. B89 durable transaction is independent;
this candidate intentionally cannot be passed as a completed B89 prepared
admission. B103 review(force=true) is separate; review(force=false) remains
required. No actual compile, test, DB/credential/media read, external
account/model/network, upload or Worker operation was performed here.

## Original source mappings

- `rust/src/bilibili_publish_v1.rs::Request, MediaRef, VideoPart, prepare`:
  full direct typed DTO including required UUID task and required Value meta,
  optional UUID account/batch, default storage type, default mode, default
  force_retry=false, typed list and cover. Unknown fields remain ignored;
  duplicate typed fields rejected; UUID parsed/canonicalized using existing
  shared C parser. Json extraction precedes native config/DB gate. Then
  native enablement + original Bili Boolean default true setting, force
  conflict, mode conflict, exact typed B97 meta normalization, original
  C media plan (implicit P1 or exact P1/P2, distinct storage keys and
  per-part title/cover checks), then credential producer. Input numeric
  raw lexemes retained for B97 qualification. Metadata Value last-wins,
  not typed duplicate rejection. Body/depth/Value/header and timestamp
  conservative holds remain; detailed Axum extraction text not yet qualified.
- `rust/src/bilibili_account_v1.rs::publication_credentials,
  credential_values, cookie_header, normalize_cookie, cookie_parts`:
  original default settings key only, whole Value qualification then
  three-field projection. cookie_enc wins if nonempty; otherwise compose
  SESSDATA and bili_jct in exact order with separator. Trim Unicode and
  optional case-insensitive Cookie: prefix. Only empty saved normalized
  cookie allows startup Cookie fallback, which Rust trims but does not
  normalize. Prefer last nonempty embedded bili_jct; then stored jct;
  then startup csrf. Exact ASCII 12–80 CSRF. Default fingerprint absent;
  Rust default does not require selected-account SESSDATA check.
- `selected_publication_credentials`: exact active Bili UUID row only,
  selected account does not fall back to global settings whatsoever.
  No selected secret returned for inactive/foreign/oversized entries.
  Original outer secret compatibility decoder, JSON detection after trim,
  explicit cookie_enc/cookie and bili_jct_enc/bili_jct absence-only aliases,
  no browser storageState fallback, nested secret decode and explicit vs
  embedded CSRF mismatch conflict before canonical header. Original
  credential_values decodes reconstructed cookie_enc again; preserve this
  double decode and selected strict SESSDATA plus matching bili_jct after
  header normalization. Selected SHA256 exact B97 cookie+NUL+optional
  rotation micros big-endian. PostgreSQL epoch microseconds with finite
  usual year1–9999 scope; extreme Chrono timestamps held, no fake epoch.
  Only fingerprint leaves helper, not cookie or token. Decode allocations
  and in-situ credential JSON buffers cleansed; selected-row query result
  is released and no secret logged.
- `rust/src/secret_compat.rs` and `providers::decode_secret`: reuse current
  authenticated original dbplain/Fernet compatibility and explicit 16 KiB /
  CRLF guard. NUL/invalid header/unsupported extreme size and depth are
  held safely; no new secret format or retrieval mechanism.

## Hard qualification and remaining chain

Both C effectful entry points fail 501 before DB or credential operations
unless a separate explicitly reviewed build sets numeric
`VR_ENABLE_QUALIFIED_BILIBILI_PREPARE=1`; no repository target sets it.
No HTTP caller is introduced. No task review approval flag accepted from
request. A successful candidate consists only of canonical task/batch/account,
typed metadata snapshot, normalized media references and selected fingerprint;
does not prove review, file existence, ownership or admission. Actual
`publish_review::ensure_approved` must use this exact typed snapshot, current
settings/subtitle fingerprint and force=false semantics (cache except
config_missing), then B89 original Task/batch/asset/P2/legacy pin/physical
file checks and atomic intent/lease/inbox, with correct standalone batch
binding. No bypass of those checks or raw ingress gate introduced. Rust
Worker still owns actual external upload/edit/provider and credential rotation
revalidation. Do not call B89 using a candidate until all these stages are
independently qualified.

Later source acceptance: differential typed DTO defaults/duplicate/UUID and
error precedence, meta numeric/Unicode, exact P1/P2/cover storage plan;
isolated synthetic selected and default credential fixtures including alias
null, nested raw/encoded/double decoding, duplicate cookie components,
mismatch/missing session/CSRF, rotation null/negative/positive/infinite,
inactive/foreign/nonexisting, no fallback for selected, fingerprint golden
bytes. No real keys, accounts, media or live provider in qualification.
Full actual endpoint requires B97+B108+B89+force=false review integration and
actual isolated HTTP ledger tests; no status promotion in this draft.
