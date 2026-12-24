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
