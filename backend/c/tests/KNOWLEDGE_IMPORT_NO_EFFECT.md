# Actual multipart knowledge import: zero-effect receipt subset

Source comparison: Rust `subtitle_knowledge_import_v1::{resolve_format,srt_entries,
parse,import,router}` validates the opt-in, multipart fields and full file,
filters JSON nonobjects, maps CSV headers/aliases and SRT cues. Its per-item
import loop fills defaults, normalizes aliases, skips incomplete term/document
rows, deserializes typed `Upsert`, and calls `subtitle_knowledge_write_v1::create`.
That create's gate and `validate` precede any embedding/config/database work.
The existing knowledge row preparation helper already has isolated source
oracle coverage. Original receipt counts filtered rows, 1-based row positions
in the filtered sequence, at most 50 fixed/truncated errors, and successful
IDs. Frontend `KnowledgeBasePage.tsx::importKnowledge` consumes the counts.

This patch upgrades the existing HTTP partial parser only for complete
batches where no row can reach any DB/model operation. Original multipart
receiver, auth, gate, body/time caps, MIME, reservation, disconnect and
detached ownership remain unchanged. JSON documents fully pass existing
parse/depth/row limits before the row loop. CSV validates/counts all records,
then materializes bounded rows; SRT counts cues, and any nonempty SRT holds
because its document rows are eligible. Empty results, skip rows and
qualified fixed pre-model schema/validation failures yield original 200
`{format,parsed,imported:0,failed,skipped,ids:[],errors}` receipts. Any eligible
or uncertain row aborts the entire C batch at the existing 501 without
returning a partial receipt. No additional DB connection, model, credential,
network, file access or mutation is introduced.

Additional conservative holds: whole JSON numerical magnitude above 1e308
(may be valid in Rust), decoded shape >524288 values, nonqualified row
preparation/shape/materialization, and near-bound rejected confidence
values (float rounding ambiguity). A confidence error is qualified only
well outside [0,1] (on either side by more than 1e-6). A sources error with
any explicit confidence is held because confidence takes precedence and
numeric conversion can differ (including a C value rounded into range).
No dynamic input text
is emitted as an error, so original 1000-scalar cap is trivially satisfied.
Existing parser caveats remain; this is not full import parity.

Actual dual-entry browser/HMAC differential:
```sh
python3 -B -u backend/c/tests/subtitle_knowledge_import_validate_differential.py
```
Using only disposable PostgreSQL synthetic settings and numeric-loopback
trap, check original invalid/gate/auth/multipart/size/receive-slot regressions,
empty JSON/CSV/SRT, skip/default/last duplicate/filter behavior, mixed
pre-model failures + first 50 error positions, full 501 hold when any row
requires create or is uncertain. For safe exact Rust/C pairs and C-only
holds assert unchanged DB fingerprints and zero trap hits. Never send
eligible enabled Rust requests. No route status promotion or deployment.
