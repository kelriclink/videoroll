# YouTube browser PATCH/DELETE source gateway completion candidate (B88)

Source-first: `rust/src/browser_gateway_v1.rs::{decode_path,legacy_allowed,native_extension,dispatch,router}`
allow only `/youtube/sources/{id}` for PATCH and DELETE; the original browser
boundary forwards the same method/body/URI and the inner concrete Axum route
extracts UUID before JSON. `rust/src/youtube_sources_v1.rs::{SourcePatch,SourceRead,
patch,remove,load,valid_interval,valid_limit,normal_opt,display_name,router}`
defines the actual transaction and typed UTC receipt. Standalone
`legacy_service_v1.rs::{Boundary,guard,router}` and `parity.rs` authorize the
same concrete adapter through its separate service HMAC, not browser auth.
Checked original bootstrap/migrations, `rust/tests/youtube_sources_v1_isolated.py`,
and `src/web/src/pages/YouTubeSourcesPage.tsx::saveSource/removeSource`.
Existing C source mutations were already active behind these distinct guards;
no new route registration, method acceptance, lexical UUID acceptance,
credential path, scan, resolver, provider, or write authorization.

The existing wildcard remainder now refuses authenticated canonical
unlisted PATCH/DELETE operations with the original browser 404, instead of
501 or accidentally falling into a path-prefix source operation. The
standalone exact adapter boundary remains unchanged. Existing concrete
source mutation validation is narrowed to the exact selected path, accepts
the same canonical 36-byte UUID spellings as before, and rejects suffixes.
No raw aliases are tested or newly trusted; the global LWS raw-target
normalization and noncanonical UUID fidelity remain held.

PATCH uses the original complete typed optional-field extraction before
business rules: known duplicates fail typed validation even when null;
unknown fields remain ignored, i32/bool/string types checked, syntax and
typed rejections distinguished, Path before Json, same MIME helper as
other native handlers. Business checks preserve interval -> limit ->
license order and exact messages/prefixes. Serde's plain
Option<Option<String>> maps literal null to outer None (keep previous
proof_url/display_name), unlike a present whitespace string, which
normalizes to SQL NULL (explicit clear). Preserve the existing single
UPDATE transaction and all unrelated scan history, locks and fields.
The postcommit SourceRead now uses the same five typed UTC fields
(0/3/6 microsecond precision) as the already qualified list projection;
create, scan and other loaders are deliberately untouched. DELETE retains
the same direct UUID DELETE, returns the original {ok:true}, and both
mutation paths use the exact stable not-found/internal/business response
mapping. No schema/auth/config changes.

The actual synthetic fixture
`tests/youtube_gateway_source_mutations_differential.py` exercises sequential
pairs for browser and standalone Rust/C with separate generated auth tokens,
private no-network PG via checked Unix socket, distinct loopback-only namespace,
numeric canonical HTTP, response caps/no redirects, exact binary/source fences,
and reviewed owned-proc identity/readiness/reaping/trace and PG cleanup.
The existing B83 startup socket identity stabilizer requires the exact
final owned tuple before SQL. All trace PID/TIDs must be independently
absent before fixture deletion/release. Literal query `?ignored=1` on the
canonical mutation paths is tested as ignored input, not a path alias. All
rows are synthetic; source URLs are inert ledger text and never accessed.
It compares successful wire DTO and physical rows, including null/trim/Unicode,
range endpoints, active scan lease/history, exact stable error ordering,
unknown field behavior, typed rejection status/MIME and no-write, canonical
wrong-method/suffix 404s and browser/standalone auth fences, missing and replay
DELETE, statement rollback, and unrelated task/ingest/workflow/operation
ledgers. No Worker, source scan, upstream request or provider is invoked.

Pending independent exact source review and actual differential.
Dynamic Rust serde/Axum field/line/column and Path diagnostic body text
are explicitly qualified only as status/MIME/no-write holds, not exact
body parity. Object-only C extraction retains a conservative hold for
valid full positional serde struct arrays; embedded NUL text is refused
before PostgreSQL, and extreme JSON depth/body or invalid persisted
Chrono times are not claimed fully equivalent. Normal canonical business
bodies and SourceRead are expected byte-semantic matches. Raw ingress,
whole-route contract verification and production deployment remain
separate. Inventory statuses are unchanged pending actual evidence.

## Follow-up: positional SourcePatch (source-only)

Re-read Rust `browser_gateway_v1::{decode_path,legacy_allowed,dispatch,router}`,
the distinct legacy service HMAC boundary, and
`youtube_sources_v1::{SourcePatch,patch,valid_interval,valid_limit,normal_opt,display_name,load}`.
The canonical `PATCH /api/v1/youtube/sources/{id}` was already routed to the
C native transaction through the same service handler used by standalone
HMAC. The earlier B88 fixture explicitly held Rust's successful full seven-field
serde struct sequence at C 422; now map and complete positional forms resolve
the same typed field nodes (license, proof_url, enabled,
scan_interval_minutes, scan_limit, auto_process, display_name). Duplicate
known object keys still reject; all field types are checked before interval,
limit and license business rules. Null preserves, present whitespace clears,
display normalization and the existing single transaction/postcommit read are
unchanged. No new raw path, provider, scan, auth or network behavior.

The existing bounded Rust/C fixture now contains full sequence no-op,
multi-field mutation, Unicode truncation, explicit whitespace clear, and
typed-vs-business failure cases with only-target and unchanged-DB assertions
for both browser and standalone role. The fixture was edited but **not
executed** in this source-only wave. No compilation, database, producer,
live endpoint or deployment evidence was added. The PATCH wildcard
inventory now acknowledges partial source coverage; it remains
`inventory_only`, not contract-verified. Noncanonical UUID/raw-target
normalization, dynamic Axum diagnostic text, oversized/deep JSON and
overlong sequences remain held.

## Follow-up: POST manual intake transaction coordination (source-only)

Rust `browser_gateway_v1::legacy_allowed/dispatch` permits the canonical
POST `/youtube/ingest`, and the independent `legacy_service_v1::Boundary`
permits the same concrete adapter under service HMAC. The web manual path is
`TaskNewPage.tsx::createYouTubeTask`. The actual Rust chain is
`legacy_contracts::youtube_ingest`, `verify_proof`, and
`scheduler::create_youtube_source_task_inner`; the latter always takes
`pg_advisory_xact_lock(hashtextextended("youtube:<video_id>", 0))` before
reading the unique intake ledger. The source scan path in
`youtube_sources_v1::scan_by_id/scan_start` claims a lease and invokes
`sources::scan_claimed` → `scheduler::create_scanned_youtube_task` → the
same lock and transactional source lease check. Existing C remote auto and
home-scanned intake already use that exact namespaced key.

The existing C manual intake function `vr_youtube_ingest_create_task` and
ordinary source-scan insertion `scan_create_task` locked the *bare* ID
instead. That bypassed Rust and C peer serialization even though the unique
ledger fallback often concealed the divergence. Both now hash the SQL text
`'youtube:'||$1::text` with the canonical video ID; the scheduled strict
variant retains the same effective key it had before. The subsequent
ledger lookup remains the raw platform ID. The existing lease check,
unique-conflict rollback/winner behavior, task/ingested row writes, proof
postcommit update, and scheduler/workflow policy are not rewritten.

Added source for a private PG/HTTP differential in the existing B88
harness: a task INSERT trigger checks the current backend's actual granted
64-bit advisory lock via `pg_locks` (not an inferred lock from dedupe
success); paired browser and standalone Rust/C requests require fresh 201,
identical receipt fields, canonical task/proof/ingest row state, no
workflow or unrelated ledger changes, replay 200 without proof overwrite,
authorization denial, and mixed Rust/C duplicate contention. No network
or worker is required for manual intake. The fixture was **not run**:
compilation, manual scan runtime contention, external source resolution,
feed downloads, raw ingress and full POST wildcard compatibility remain
unverified. POST wildcard inventory is now partial source coverage,
`inventory_only` only, not a complete implementation claim.

### Source-resume DELETE/PATCH identifier and receipt

The original `youtube_sources_v1::{patch,remove}` uses `Path<Uuid>` and the
browser gateway admits a single nonempty source segment. The C mutations now
normalize literal 32-character simple hex alongside the original 36-character
hyphenated form; uppercase is normalized without rewriting any other path.
The existing scan parser is unchanged. DELETE reserves the fixed success
receipt before its parameterized auto-commit, matches row-count/not-found
semantics, and does not manufacture a receipt if the command is unacknowledged.
The wildcard DELETE inventory is now partial, not contract-verified. Raw
URI alias, braced/URN spellings, dynamic Path diagnostics and post-effect
connection loss remain outside the verified subset. Existing and new paired
fixture cases are source-only and not re-executed here.

The native Rust `GET /youtube/sources/{id}` service detail is also wired for
the standalone C `youtube-ingest` HMAC role using the existing typed PATCH
read-back projection. The browser wildcard still refuses this operation;
it is not a new legacy inventory row. Positive/missing/auth/no-write paired
HTTP fixture source is included; no live test or deployment yet.

Source detail uses a bounded deferred read-only transaction: 3s statement,
250ms lock budget, checked rollback and cancellation before returning the
projection. No DB work on the HTTP reactor. A local lock/qualification
refusal may be 503 rather than waiting indefinitely as the Rust service can.
