# JSON import recursive Value semantics

Original contract: `rust/src/subtitle_knowledge_import_v1.rs::{parse,import}`
first parses a `serde_json::Value`, selects the last `items` key, filters
non-object rows, adds defaults only to absent fields, splits string aliases,
then attempts typed `Upsert` and calls
`subtitle_knowledge_write_v1::{create,insert}` for each qualifying row. This is
not direct typed HTTP JSON: duplicate decoded keys in **every** object are
last-wins, including nested arrays/objects under `sources`, then PostgreSQL
JSONB stores that materialized Value. The earlier enabled C batch parser
rejected every nested duplicate at admission, even when the retained Value was
valid, preventing actual term persistence and the remaining ordered batch.

`vr_knowledge_import_parse_batch` now recursively canonicalizes bounded
imported JSON objects before preparing rows, instead of requiring nested
uniqueness. `yyjson_mut_obj_put` compares decoded byte lengths and replaces the
earlier value. Whole payload depth/shape proof, 128-member per-object maximum,
2000 filtered object-row cap, output bounds and cancellation remain. The direct
`/subtitle/knowledge/items` typed extractor is unchanged; duplicate recognized
fields still reject. No provider, persistence, or receipt is synthesized.
Original `subtitle_embedding_infer_v1::load_db`/`embed` no-key term fallback,
`normalize_term`, advisory-lock identity and transaction behavior are unchanged.
Source numeric qualification, local provider, raw HTTP framing and full error
parity remain partial.

`backend/c/tests/knowledge_import_duplicate_http.py` is an isolated fixture of
actual original Rust and enabled C gateway and subtitle-service HMAC routes.
It compares both ordered import receipt and JSONB source/alias/term state with
nested duplicate decoded keys, filtered rows, dedupe update, skip and semantic
failure. It checks unchanged direct typed duplicate rejection and the C-only
object-size hold without writes. The fixture uses only no-key OpenAI term
fallback, never an actual provider request. Source-only migration: fixture
syntax and Git whitespace checked; no runtime test/compile/deployment performed.
