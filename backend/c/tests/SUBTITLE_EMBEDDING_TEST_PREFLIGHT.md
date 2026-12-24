# Embedding diagnostic typed preflight (partial)

Source-first comparison: original `subtitle_remaining_v1::{EmbeddingTest,
embedding_default_text,embedding_test,router}` uses serde typed extraction.
Map: text default is "hello world"; missing Option fields or explicit null
are None, unknown fields ignored, known duplicate fields rejected. Sequence:
Serde derive 1.0.229 `expr_is_missing_seq` requires all nine fields because
only text has explicit default; extra positional members are rejected. The
eight options are six strings, f64 timeout and usize dimensions. Original
serde_json `parse_number` converts negative zero/decimal/exponent into
F64; those are not unsigned integer dimensions. Unknown Value fields are
IgnoredAny (not generic Value deserialization), including deep ignored
containers and numerics beyond f64. Typed syntax/read errors precede
semantic validation; exact dynamic serde details and mixed malformed/type
error ordering are not qualified.

After typed extraction, original trim-empty text -> 400 "text is required",
>2000 Unicode scalar text -> 400 "text too long (max 2000 chars)". It THEN
calls `subtitle_embedding_infer_v1::load`/load_db, which accesses complete
saved settings, decodes secret and resolves endpoint before applying
provider/model/key/base URL/timeout/dimension/device/model-dir overrides;
therefore even invalid override values cannot be claimed as pre-DB
semantic errors. They hold501 with any accepted text, and no provider
success/embedding response is fabricated. Original frontend
`src/web/src/api/translate.ts::testEmbedding` and original integration
`subtitle_remaining_v1_focused.py` confirm this route and blank error.

The existing browser/internal HMAC route now dispatches a pure detached
preflight after existing auth/MIME/body/slot admission. No config,
credential lookup/decode, endpoint, file, DB, model/network, or production
action. Padded owned in-situ parser copy uses raw number tokens so ignored
overflow numerics do not cause false rejection, and is scrubbed on exit.
Known numeric tokens parsed only for type/syntax, including wrong numeric
string/root types (Serde peek_invalid_type parses the number before
rejecting its type). Obvious overflow syntax400, near-f64 finite hold501,
ordinary wrong numeric type422. Duplicate detection occurs before
deserializing the duplicate value; unknown tokens remain ignored. Accepted dimensions must be lexical
unsigned integer <=SIZE_MAX (64-bit native runtime); negative zero and
floating syntax not accepted. Unknown depth is allowed within the bounded
2MiB/524288-value budget. Raw NUL, malformed JSON status400 plain;
known duplicate/type errors 422 plain (not exact serde location).
Cancellation hold503; no input text or key echoed. No raw ingress changes.

Actual isolated dual-entry fixture:
```sh
python3 -B -u backend/c/tests/subtitle_embedding_test_preflight_differential.py
```
Synthetic loopback trap config and disposable PG18 original Rust/C. Only
original typed/malformed/pre-DB text failures sent to Rust; valid and
ambiguous C-only501. Check auth/MIME, Unicode scalar count, full positional
array, optional defaults, duplicate order, ignored deep/huge numbers, typed
numeric syntax and bounds, static exact errors, DB and trap unchanged.
Registry stays inventory_only and is marked partial only (not implemented
or contract_verified) after actual differential and independent review. No real transport/model/access/deployment.

## Dormant synthetic local post-load receipt

Original `subtitle_remaining_v1.rs::embedding_test` complete typed handler,
`subtitle_embedding_infer_v1.rs::load_db/embed` and frontend
`src/web/src/api/translate.ts::testEmbedding`/`EmbeddingTestResponse` reviewed.
Text trim/empty/2000 Unicode scalars precede load. Already loaded local
provider is normalized; local settings dimensions are 1..4096 and load
clamps timeout5..600. For admitted fictional loaded settings, provider
trim ASCII lower, model trim nonempty/<=512 scalars, key then base override,
timeout finite1..600, dimensions1..4096, directory/device raw overrides.
Local `embed` checks exact untrimmed device ASCII-case-insensitive allowlist
and text guard, then trusted root/requested canonical directory/model path
and invocation. Returned local Value's embedding array narrowed f64 to
finite f32, exact dimension and at least one nonzero. Only then original
handler returns five fields provider/model/dimensions/expected_dimensions/ok.
Invalid inputs sanitized400; local vector failure sanitized502 in
`error.rs`. The successful local receipt's ok is always true because
`embed` already rejects length mismatch.

`vr_local_embedding_receipt` standalone test-only composition uses
already-typed synthetic local settings and already-returned normalized
Value with prior trusted path/runtime success injected. No settings read,
actual credentials/keys/base/endpoint (presence only, conservative hold),
nonlocal provider, model directory value, path, runtime, filesystem,
host/device telemetry, network, DB or live HTTP. Directory override
presence can be injected with synthetic prior path success; no actual
path transfer. No production route/status/registry change; preflight's
501 remains deliberate, this is not real successful provider execution.
Existing `vr_subtitle_embedding_response(VR_EMBEDDING_LOCAL,...)` called
for qualified returned Value, not a new replacement decoder. Its error
maps original sanitized502. Bounded metadata 4096 bytes/text65536 bytes,
Value precondition normalized unique keys, depth127/node8192/string
bytes1MiB, serialization1MiB. Numeric array specimens limited to exact
ordinary f32 integers abs<=2^24 or real multiples1/256 abs<=32768; raw,
ambiguous f32 boundary/other numeric variants conservatively held (existing
standalone decoder tests cover broader numeric behavior separately).
Non-numeric elements still decoded to original errors. No raw body parse
or claim typed extraction parity beyond already-typed fixtures.

Rust source extraction includes exact text/override/device/returned vector
and final DTO; only load/trusted path/runtime and unused key/base access
replaced with supplied synthetic premises. Tests exact success, Unicode
model/text rules, timeout and dimension boundaries, override precedence,
raw untrimmed devices, wrong/missing/zero/mismatch vectors and successful
real C decoder. Positive receipt internal only. Run with compatible
`VIDEOROLL_SERDE_JSON_RLIB` and
`python3 -B backend/c/tests/local_embedding_receipt_differential.py <binary>`.
