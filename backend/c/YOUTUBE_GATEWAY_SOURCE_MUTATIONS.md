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
