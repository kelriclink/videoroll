# Remote model catalog (partial, no production network)

Before implementation: original `rust/src/subtitle_remote_models_v1.rs` entire route, public-address exclusions, URL endpoint construction, DNS all-answer validation/pinning (max16), disabled proxy/redirect, 5s connect/15s transfer, token decode after pinning, 2MiB response budget, first500 rows, first duplicate metadata, sorted first200 ID and details; `rust/src/providers.rs::read_catalog/decode_secret`, `rust/src/secret_compat.rs` Fernet/legacy limits, `rust/src/error.rs` public errors, `rust/src/browser_gateway_v1.rs` valid_provider/decoded route allow-list and `rust/src/subtitle_providers_v1.rs` route. Frontend `src/web/src/api/translate.ts::remoteProviderModels` requests exact provider ID and model IDs + optional limits. Original fixture `rust/tests/python_rust_subtitle_render_diff.py` uses local /models mock and denies metadata host.

C default build implements saved provider ID admission (ASCII provider grammar from browser), exact first saved ID/current catalog count <=200, URL lexical checks, literal restricted address rejection and explicit 501 for valid public HTTPS. It does **not** resolve DNS, select/decrypt token, or construct/dial HTTP network client. The DB query only projects count + selected provider URL, not secret; bounded 3s statement in existing serialized DB lane, no writes. Existing off-loop bounded filesystem worker uses copied ID; The initial C standalone subtitle-service was excluded by its registry; later actual Rust standalone test proved this was a gap, not original allow-list parity (see HMAC admission follow-up below). URL parser is conservative for non-ASCII/control/backslash/ambiguous authority; no claim of full WHATWG URL equivalence. Raw normalized encoded separators/static alias issue remains production cutover blocker.

Only a separate Debug-only, non-installable build with explicit CMake option `VR_TEST_ONLY_MODEL_CATALOG_LOOPBACK=ON` contains the mock transport/secret parser. Also requires original test env flag `VIDEOROLL_V2_ALLOW_TEST_MODEL_CATALOG_LOOPBACK=1/true` and exact original literal HTTP 127.0.0.1 origin (no alternate IP spelling, DNS, proxy, redirect, nonloopback or public HTTPS). The literal is asserted again immediately before transfer. 5s connect/15s transfer, cancellation, 2MiB Content-Length and callback body bound, serde-compatible 127 depth before parse, bounded 500/200 sorted/dedup first metadata and exact Unicode character count, numeric positive JS-safe limits; use original authenticated secret decoder with only synthetic test key, scrub temporary token and header. Control/CRLF handling is explicit. No live transport or public DNS/TLS/address pinning design is claimed; dormant egress policy was not linked into this route.

Run in isolated tree:
```
cmake -S backend/c -B backend/c/.deps/cmake-test-remote-catalog -DVR_WITH_BACKEND_LIBRARIES=ON -DVR_TEST_ONLY_MODEL_CATALOG_LOOPBACK=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build backend/c/.deps/cmake-test-remote-catalog --target videoroll-c -j1
VIDEOROLL_RUST_TEST_BINARY=/path/to/videoroll-v2 python3 backend/c/tests/subtitle_remote_models_differential.py
```
Use existing default Debug binary with opt-in OFF. Actual Rust/default C/fixture-only C APIs use random disposable PG18 and one numeric loopback mock, synthetic generated Fernet and dbplain tokens, no real secret/network. Compare malformed ID, URL/credential/query/fragment/restricted origin/absent catalog/size errors, default no-wire proof even env true, exact model DTO/Unicode/duplicate/limits, token redaction/invalid token no-wire, false redirect/upstream/oversized body/deep JSON errors, immutable DB. Default object symbol audit: no curl_easy_perform, getaddrinfo, vr_secret_compat_decode. Mark partial/inventory_only until production pinned HTTPS transport verified.

## Whole-catalog preflight and resource safety follow-up (8c8e64f7 base)

Re-read original Rust `remote_models`: Path<String> length check, whole
JSONB via `providers::read_catalog`/SQLx serde_json Value, maximum 200
provider rows, first matching string ID, base type/length, then URL and
pinned client before credential decode and streaming result. Database
decode failures map to 500 generic detail via original AppError. Stored
PostgreSQL JSONB already resolves duplicate object keys last-wins; original
first provider ID duplicates are array order, never map order.

Default C actual reader now qualifies whole stored catalog before selecting
a provider. SQL checks serialized byte size first, then recursive JSONPath:
known container at depth127 (the 128th enclosing container) or numeric
magnitude >=1e309 returns500, before target/count. Values >1e308 but below
that clearly-invalid extreme and serialized >2MiB are conservative
C-specific 503, not original parity. SQL JSONB::text may still materialize
the entire stored value inside PostgreSQL; this bounds the application
projection and subsequent path scan, not hard database memory usage.
Selected base URL text only projected when type is string and length
<=2048; too long returns original400 without transferring the whole URL.

The real existing GET worker uses cancellation-aware trylock (up to 3s
lane admission), read-only REPEATABLE READ transaction and per-statement
3s timeout. Always roll back, release lane and discard result. These are
not an overall absolute deadline or immediate in-flight libpq cancellation
guarantee. Public HTTPS/DNS remains held501 and the default object
does not select, decrypt, or transmit credentials. Debug-only existing
literal-loopback mock now selects the synthetic credential only after
endpoint admission, in the same read-only snapshot (no key returned for
public/rejected/disabled origins); frees result, rolls back and unlocks
before fetching; clears the owned encoded copy. Same-snapshot rotation
semantics follow SQL transaction isolation, not a separately interleaved
rotation test. No new default transport or route registry changes.

Strict sequential isolated regression job wc_job_Ji2yMvxZZ1BNCSb1 exit0:
25 actual Rust/C typed catalog/URL rejection pairs, deep 126/127
boundaries, ignored overflow before 201 count, duplicate object keys and
first duplicate ID, 2048/2049 bytes, C-only oversized/ambiguous holds,
default public501, auth and unchanged full settings fingerprints. Actual
blocked queries, health, two-slot admission, 3s lane/SQL and cancellation
recovery. Original Rust service **does** mount remote-models: actual
standalone HMAC empty-URL request returned original400, C404 at that baseline (fixed for canonical safe IDs by the follow-up below).
The initial diagnostic used the reserved example.test fixture hostname
and unexpectedly attempted original Rust DNS lookup (502; no provider
connection or key transmission); corrected final tests use empty URL
before original standalone invocation and keep public origin C-only.
That batch did not expose a new HMAC handler, pending standalone path and
authentication review. Existing Debug-only literal-loopback mock suite
passes encrypted/no-key synthetic tokens, 8192/8193 byte boundary,
redirect/error/body budgets, response DTO and zero settings writes.
No real model calls or production changes. Both binaries rebuilt from
changed object and verified unchanged exact-base static archive hashes
with strict C17 warnings and contract-audit. Full integrated CMake
rerun required at merge.

## Standalone HMAC admission (0b093b19 base)

Source-first review: original `legacy_service_v1.rs::Boundary::new/guard/matches_path`
filters the exact Rust `parity.rs::V1_ADAPTERS` tuple against the service catalog;
missing credentials returns401, wrong HMAC403, unmatched role/method/raw literal
path404 after auth. The Rust router merges `subtitle_providers_v1::router` and
extracts provider `Path<String>` (decoded UTF-8, nonempty, <=128 bytes). Original
`remote_models` then uses the same catalog/preflight/secret/response behavior for
standalone and browser requests. The browser additionally validates ASCII-safe
provider IDs before handler entry. C `update_contracts.py` missed Rustfmt's trailing
comma on a multiline tuple; accepting it changes exactly one standalone registry
entry (GET remote-models false to true). No other routes or contract status change.

C standalone dispatch is exact subtitle_service+handler after HMAC guard and
registry admission, reusing the existing deferred read-only provider preflight.
Canonical ASCII alphanumeric, underscore and hyphen IDs (<=128 bytes) admitted;
long ASCII ID returns original400; browser refusal stays unchanged. Broader
standalone punctuation/Unicode IDs are deliberately not qualified (404), and
libwebsockets normalizes encoded static/slash/dot aliases before C dispatch;
C may admit an alias Rust rejects. This is a known raw ingress incompatibility,
not a path fidelity claim or a production cutover approval. No new mutation,
write, secret selection or network transport in the default build. Public HTTPS
and DNS remain held501; explicit Debug-only, environment-gated exact literal
127.0.0.1 mock supports HMAC just like browser in isolated test builds only.
All original deterministic refusal fixture URIs target no DNS/transport; valid
public origin invokes only C.

Regression extends existing preflight suite to compare the same 25 cases in
both browser and HMAC roles, plus HMAC canonical IDs, byte-length boundaries,
nonempty-body POST/PUT/DELETE refusal, token, wrong service role and API prefix isolation, genuine query,
known ID/path alias differences, default public501 and unchanged settings row.
The separate mock suite compares synthetic encrypted and no-key DTOs in actual
HMAC requests and verifies default/unauthenticated/held requests produce no mock
hits. Full path fidelity and real pinned HTTPS transport remain unresolved;
route stays partial/inventory_only.

Evidence: strict isolated job `wc_job_XvcaMIe4BO0y-CyT` exited0 after
sequential preflight differential, mock differential and existing subtitle
gateway GET regression. All three passed. Original source starts with full
HMAC token binding; no real credentials, production request or public
network call. The first test attempt `wc_job_NNmTDWNHDqaDREVB` passed
preflight/ID/auth checks but a bodyless wrong-method request timed out on
C's existing HTTP body handling; corrected regression supplies a nonempty
fixture body for POST/PUT/DELETE and compares 404. No claim of bodyless
wrong-method fidelity; no new write handler. Base 0b093b19 default and
mock archives copied and SHA-256 checked before/after linking two changed
objects, both compiled with strict C17 warnings as errors. Both
contract-audits: 217 routes, 153 implemented, 32 partial, 74 service
allow-list and 0 contract verified. No production change or cutover.
