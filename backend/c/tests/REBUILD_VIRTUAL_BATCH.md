# Dormant synthetic knowledge rebuild batch loop

Original `rust/src/subtitle_knowledge_rebuild_v1.rs::rebuild` (typed gate,
loaded embedding config, exact ordered row selection, per-row loop,
transaction begin/savepoint/update/rollback/release/commit, result DTO),
`subtitle_embedding_infer_v1::{embed_text,model_key,hash_text,vector_literal}`;
original `translation_knowledge_items` schema, frontend
`KnowledgeBasePage.tsx::rebuildEmbeddings`, `api/translate.ts` receipt.
Current C preflight holds before actual inference; B41 private read-only
zero/skip-only fixture cannot process any nonempty embedding text. This
standalone test-only core begins with **already-selected ordered fictional
rows and hypothetical qualified loaded settings**. No selection/query,
actual config, credentials, DB, provider, or model. No live route change.

Original transaction begin even for zero rows; each row aliases are array
string-only and nonblank after trim, but raw retained for embed_text, skip
if empty. Embed error increments failed and stores first20 errors in order,
no savepoint. Successful already accepted vector yields literal/hash,
then savepoint. UPDATE success -> RELEASE -> rows_affected>0 increments
updated, else failed with fixed disappeared message. UPDATE error ->
ROLLBACK TO then RELEASE -> failed/error. Any begin/savepoint/rollback/
release/commit error is fatal, no summary. No live SQL or database errors
accessed. Fixture injects only fixed fictional unavailable error and
fixed fictional update error display string; arbitrary actual error
messages not claimed. Actual source catches all embedding failures.

C `vr_rebuild_virtual_batch` uses existing REBUILD text/hash helper and
existing binary32 vector literal helper; exact finite accepted vector
count1..4096, local nonzero (OpenAI zero allowed), synthetic settings
model key only, no endpoint/path/model/credentials. Virtual event flags
are inert; attempt trace shows begin/commit and per-row embed/savepoint/
update/rollback/release bits; **virtual_committed** list means only which
fictional successful tuples would be included if injected commit succeeds.
No actual transaction, SQL, writes, data or receipt ID. If any fatal
synthetic event occurs, return only internal error/trace, no summary or
virtual committed tuples. A successful internal status0 is not HTTP or
actual rebuild completion. No actual model/files/network/host/route.
Do not claim real DB rollback/success semantics; only ordered whole virtual
events and original branch/counter behavior.

Conservative fixture caps 512 distinct canonical fictional row IDs,
selected text total2MiB/row existing text helper bounds and alias cap,
65,536 reached accepted vector components total, model<=4096 UTF8 bytes
no NUL, body4MiB. Qualified input premise excludes raw row/settings
serialization, filtering/ordering/DB reads. Alias nonstrings represented
as absent spans (already normalized Value projection); no raw JSON
parsing parity. Hold unqualified specimens, no partial result. Nonreached
vector outcomes ignored in skip or failed embed, as original.
Standalone EXCLUDE_FROM_ALL test linked only to existing pure helper
components via static service library, no new production linkage.

Actual Rust source-extracted batch loop, model/text/hash/literal and
summary; virtual event functions replace actual external operations and
track attempted state. Tests 146 exact loop/result combinations (including
128 exhaustive single-row event flags, zero rows, mixed outcomes, fatal
with prior provisional successes, cap20 ordering, alias skip) plus
conservative holds and precedence. Verify no fatal returns any summary
or committed tuple, first20 errors but full failed counts. Run with
compatible `VIDEOROLL_SERDE_JSON_RLIB`, `VIDEOROLL_SHA2_RLIB`,
`VIDEOROLL_HEX_RLIB` and
`python3 -B backend/c/tests/rebuild_virtual_batch_differential.py <binary>`.
