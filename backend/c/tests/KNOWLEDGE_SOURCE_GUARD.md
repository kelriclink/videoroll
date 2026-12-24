# Generic term source serialization qualification (dormant fixture)
Source comparison: Rust `subtitle_knowledge_write_v1::{Upsert,validate,create,insert}`
uses derived typed map/sequence deserialization, `sources: Vec<Value>`
and `json!(sources)` bound to PostgreSQL JSONB. The source objects and
arrays are recursively parsed with serde_json's default recursion limit;
typed unknown fields are skipped. A Value object collects duplicate
string keys last-wins, including nested objects; PostgreSQL JSONB also
keeps the final duplicate value of a serialized object. Exact integers in
the inclusive signed/unsigned 64-bit JSON ranges have identical JSONB
numeric values. Real/exponent tokens, -0, out-of-range integer tokens,
and NUL-bearing strings/keys are not qualified here. These are held
before any persistent mutation (including unsafe earlier duplicates).
The extra raw-number parse inspects only the known sources field; typed
confidence retains normal f64 behavior and ignored fields are not walked.
Depth is checked before write gate; unsupported serialization only after
typed validation, gate and ordered semantic checks. No model calls.
  
This change leaves the actual HTTP route at the existing 501 valid-body
hold. Prior source-compatible no-key constraint and DB locking are not
broadened. The dormant private fixture checks exact row state against the
Rust handler and no-write holds. Before exposing any write route, require
raw-path alias/normalization no-write tests, authenticated API and HMAC
differentials including cancellation and transaction rollback, and
independent review. No registry promotion.

Actual private PostgreSQL differential passed on 1c3a23e5 base archives,
with changed term object and adapter rebuilt directly using the same
C17 warning flags. 26 original pairs still pass; recognized depths
123/124 pass, 125/150 reject, 150-deep unknown field is ignored; exact
integer extrema and duplicate JSONB state match, six unsafe lexemes and
unsafe overwritten value hold before mutation. Gate-disabled and
semantic-invalid precedence confirmed. Pure C preparation probe and
strict syntax-only compile pass. Full integrated CMake build remains
the responsibility of the merge gate.
