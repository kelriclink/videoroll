# B97 typed Bilibili metadata preparation (source only)

Base 453ff18d, independent of B89 prepared DB admission. No HTTP route
changes, raw ingress activation, production provider/account or media access,
Worker or upload, compile, actual test, or status promotion in this draft.

## Source mapping and real internal service boundary

- `rust/src/bilibili_publish_v1.rs::normalize_meta`: object and compact
  Value size <=64 KiB, copyright default **1** (not ArchiveMeta's standalone
  default 2), absence-only precedence of typeid/tid, tags/tag/keywords,
  comma/fullwidth comma split, Rust Unicode trim, array type enforcement,
  stable exact dedup, alias removal; then typed conversion and validation.
- `rust/src/bilibili.rs::ArchiveMeta::validate`: title scalar count and
  trim/nonempty; u32 partition and u8 copyright types; stable error order
  for title/type/tags/copyright/source/topic and mission; exact optional
  typed null handling; all known extra fields and their typed restrictions,
  including subtitle open/lan with exact two-key requirement, human_type2,
  neutral_mark. Unrecognized fields are rejected, never silently dropped.
  Snapshot retains title and source whitespace, empty default strings and
  null topic/mission, and all validated extras. This is typed review/admission
  metadata, not the older synthetic UPOS archive request body.
- `rust/src/bilibili_account_v1.rs::selected_publication_credentials`:
  SHA256 of qualified selected normalized cookie bytes, NUL, optional signed
  rotation timestamp microseconds big-endian, lowercase hex. The default
  account explicitly has no selected fingerprint. This internal primitive
  requires the actual caller to independently qualify selected active account,
  source secret decode, explicit SESSDATA and matching CSRF; neither a supplied
  digest nor request data is account proof. No secret data was read.
- `recommend_type_impl`: translate_provider nonempty override/default
  provider fallback, OpenAI-only error, provider/model ID defaults. Returned
  IDs are for original provider resolution; no resolved endpoint fabricated.
  Existing C `bilibili_type.c` still owns same-snapshot candidate and AI
  choice stages; the new function neither creates candidates nor accepts raw
  request-provided IDs as validated result.
- `bilibili.rs` Worker category selection: AI choice only positive u32
  and ok=true, then fallback predictor only on original modes and positive
  u32, finally meta typeid, preserving actual classifier audit and selected
  by/predicted/meta fields. The function consumes only trusted actual
  classifier/predictor receipts and returns the audit; no transport executed.
- `bili_activity.rs::auto_select`: manual topic/mission and disabled settings
  retain original; exact bounded title/desc/tags/type/copyright/external/repost/
  summary video projection; four sequential prefix removals, Unicode trim
  and scalar limits, ASCII case-insensitive videoroll/static Chinese excluded,
  first four candidates before stable dedup, recommended-topic title. Caller
  still needs effective settings/provider, external source/summary row,
  live creator and public catalogue, candidates, eligibility and fresh
  review+remote verification before applying any selection.

The service is linked under `vr_services` but has no HTTP/Worker caller.
The prior fixture-only `bili_archive_core.c` remains unchanged, using the
same source-reviewed bounded Unicode and numeric qualification helpers as
this typed service. Canonical compact JSON reconstructs serde last-duplicate
Value semantics using existing vr_json; conservative unsupported numeric
formats (exponents, precision, out-of-range, deep nesting), malformed JSON,
unusual error-key length/characters and size/canonical-bound cases are held,
not guessed. For normal tag array errors every element is still type checked
even after 11 unique values prove the later validation failure.

## Remaining dependencies and acceptance

Before B89 wiring, use the typed snapshot after original native/platform/force
retry/mode guards and before original media and selected account/review stages.
Real credential producer, caller-owned account row rotation and approved
metadata check, storage path and prepared media verification remain. Worker
partition/adaptive activity application remains downstream of upload, not
admission. No new API alias or live request capability; no synthetic trust
boolean from a public DTO. Test later on exact private Rust/C typed values:
duplicate/alias/null/wrong types, Unicode whitespace/count/fullwidth tags,
all extras and validation precedence, canonical bytes near 64KiB, negative
rotation timestamps/default-account omission, provider selection precedence,
AI/predict fallback and activity manual/disabled/source/filter/take-before-
dedupe order. B89 actual durable admissions require separate full HTTP and
ledger differential after these and remaining prep stages qualify.
