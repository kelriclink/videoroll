# Dormant local-provider no-op knowledge rebuild fixture

Source comparison: actual V1 subtitle_knowledge_rebuild_v1::rebuild
typed extraction, gate, item_type term/document, limit 1..10000,
subtitle_embedding_infer_v1::{load_db,model_key,embed_text} and
subtitle_translate_settings_v1::{view,present,pick,i}. Original
translation_knowledge_items schema from migrations/vr_schema/
auto_migrate.py (and Rust integration bootstrap) permits legacy empty
item_type despite normal validation; aliases is JSONB whole Value.
Original exactly selects optional filters (status empty -> NULL), order
NULL verified first, verified/created/id ascending, limit. Original
loads config first, then selected rows, starts tx, skips empty embedding
text, commits. Real zero/skip-only receipt has zero updated/failed,
exact total/skipped and model/dimensions, errors empty. Usual term/
document produces nonempty "type" line and needs the model. Frontend
KnowledgeBasePage.tsx::rebuildEmbeddings and api/translate.ts::rebuildEmbeddings
display these actual counts and model/dimensions. Existing C
subtitle_knowledge_rebuild_preflight.c stays unchanged (typed gate
returns 501), no active HTTP/service/registry change.

Private synthetic fixture only: two read-only SQL queries after marker
in bounded transaction (statement 1s, lock 250ms; no hard libpq I/O
deadline, cancellation between operations). Complete settings JSONB
Value guard (byte/depth/node/finite numeric conservative subset)
before selecting exact provider local only, minimal model key/model
dimension projected. Local bypasses all actual credentials and
endpoint/model access; other providers held without reading secrets.
Raw settings, raw aliases and selected text never transfer to C.
Model default/trim and i64/nonzero/as_u64/default/clamp match Rust
for admitted settings; nonlocal/uncertain hold. Original generic
preflight errors unchanged, no route activation.

Rows use exact filtered ordered bounded selection; scope <=512 selected
rows, <=1MiB per row logical text, <=64KiB aliases and <=32768 total
JSON nodes, bounded depth and finite conservative numeric subset.
Qualify whole aliases Value even when no retained string. Original
embed_text constructs each label line, trims and drops if ends ':'.
Equivalent SQL predicate per simple field is empty after right-trim
or suffix colon (exact Rust Unicode White_Space); for aliases filter
array only string nonblank, join ', ', so only final retained string's
suffix matters. All selected rows must be proven empty; any nonempty,
unsafe or unsupported config/row holds without a fake success. C
does not execute or expose model/embedding update capability. Neither
fixture nor C alters rows/settings. No production credentials/model
paths, external networking, DB connection other than test socket.
SQL caps are fixture conservative limits, not original broad parity
or hard PostgreSQL internal allocation guarantees.

C test driver requires exact private Unix socket and random matching
marker, rejects all PG* env overrides, Unix-only libpq conninfo with
passfile=/dev/null. Harness creates a disposable Docker pgvector:pg18
instance with network none, listen_addresses empty, no published
ports, private temporary host socket directory, --pull=never. Marker
checked before settings/rows, transaction read-only. Synthetic DDL
uses original knowledge table and local config; harness fixture seed
and cleanup only. Tests original Rust source-extracted config view,
model key, embed_text, exact SELECT, loop skip prefix and receipt with
hard model-or-update trap (no live Rust API). All actual calls to
model/inference/SQL write stages absent. Positive zero/filter/skip
receipt, Unicode/colon/array rules, dimensions/defaults, limit order;
negative nonempty trap, aliases/config malformed/caps, no model
transport, lock/cancellation, marker/PG override and row fingerprints.

Build and run (test-only; one disposable private Unix PG slot):
    cmake --build backend/c/.deps/cmake-debug --target vr_knowledge_rebuild_noop_fixture_test -j1
    export VIDEOROLL_SERDE_JSON_RLIB=/opt/videoroll/src/rust/target/release/deps/libserde_json-5a094ed4810eb5f1.rlib
    python3 -B -u backend/c/tests/knowledge_rebuild_noop_fixture_differential.py backend/c/.deps/cmake-debug/vr_knowledge_rebuild_noop_fixture_test
