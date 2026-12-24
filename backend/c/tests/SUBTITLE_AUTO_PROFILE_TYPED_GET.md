# Subtitle auto profile whole Value GET qualification (d16554a6 base)

Source review: original `rust/src/subtitle_management_v1.rs::profile_get`
uses `settings::effective` (SQLx deserializes entire saved JSONB or absent
row fallback {}) and then `normalized_profile`. Root nonobjects get
defaults; recognized opaque keys copy arbitrary Value including null and
nested structures; formats, codec, ASR, subtitle mode, booleans, preset,
scales, CRF, platforms and shared-dub prefix use their existing original
normalization. Unknown fields do not appear in result. Current C
`vr_subtitle_auto_profile_read` transfers raw JSONB text, parses with
existing PROFILE_MAX 4MiB limit and normalizes via existing C rules.
Existing browser /api/v1/subtitle/auto/profile and standalone HMAC
/subtitle/auto/profile converge on the same broker read path, generic500
on read failure. Initial actual fixture found C broker used queue-service
unavailable detail on GET read/decode failures; fixed only this branch
to match original Rust AppError::Database (generic500 detail). Queue
admission/503, PUT and other broker detail unchanged.

GET-only SQL preflight now rejects known serde depth failure (container
at depth127, i.e. 128th enclosing container) and numeric overflow at or
beyond ±1e309 before transferring qualified text to C. Near-finite
extremes beyond ±1e308 are conservative holds; existing 4MiB input size
limit is unchanged, enforced before transfer. Generic500 preserves error
surface; neither size nor near-finite hold is claimed Rust parity.
PostgreSQL JSONB::text can still materialize the whole row within PG;
this is not a hard database memory/time bound. Raw Value transfer for
qualified rows is unchanged; unknown fields remain excluded by existing
normalizer, no new secret selection/output. Missing row, JSON null,
scalar, array, object, known opaque keys and all existing normalization
stay intact. PUT parsing, provider validation, SQL and write helpers
untouched. No provider/sidecar calls.

Extend existing 41 real browser/HMAC Rust/C comparisons with literal
null/scalar/array, JSONB duplicate last-wins, ignored and recognized
opaque nested depths125/126 vs127/150, numeric overflow and conservative
finite extreme/oversized holds. Complete fixture row fingerprints
unchanged. Only synthetic values and private DB, no external or
production.

First actual job wc_job_fRdAc_iyJW37QjY3 failed after all 41 original
cases passed: known invalid depth returned Rust500 generic detail, C500
with legacy queue-service unavailable detail. This precise GET-only
error detail correction is separately covered by the rerun.

Final strict rerun wc_job_sehVQNxHD_rKEzQN exited0: all 41 old dual-entry
GET cases plus new whole JSONB roots, duplicate, opaque/ignored depth,
overflow, conservative hold, auth and full row fingerprint checks pass.
Both changed objects compiled with C17 warnings-as-errors and linked
against privately copied exact d16554a6 archive hashes checked before and
after. Contract audit 217/153 implemented/32 partial/74 allow-list/0
verified unchanged.
