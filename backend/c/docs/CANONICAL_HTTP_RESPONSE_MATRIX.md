# Canonical HTTP response verification (qualified scope)

This matrix is not the V1 full contract inventory. It records named,
canonical, read-only HTTP response evidence separately. It cannot establish
raw-path fidelity, alternate ingress/transport behavior, or complete
authorization and data-domain coverage. The 217-route inventory and all
contract_verified flags remain untouched.

| Canonical route | Evidence harness | Qualified scenarios | Full verification |
| --- | --- | --- | --- |
| GET /api/v1/subtitle/dictionaries/import-presets | tests/canonical_import_presets_wire.py | Original Rust versus C actual HTTP on isolated loopback, missing/wrong dummy authentication, exact status/MIME/typed fixed DTO, harmless scalar query and repeat. Whole private public-schema ordinary-table fingerprints unchanged. Exact API argv and private PostgreSQL socket-only process trace. | Not claimed |

This harness starts a fresh owned PostgreSQL container only from the cached
image, network none, no port binding, private Unix socket and dummy token.
It starts two matching project binaries with sanitized environment and
requires a new namespace with only loopback up and no network route.
Requests are hardcoded GET and direct local HTTP without proxy or redirect.
No provider, URL dereference (the dictionary URLs are static response text),
actual account or production dependency is involved. Each private fixture
is removed in cleanup. A test execution is evidence only if both binary
identity and successful terminal job are recorded; this document alone
does not claim that a run passed.

Run evidence (base 8c265a10d8cf5ad646abe5a055201677ab93a3a2):
offline build wc_job_b2qdiPoTUsgyb6ZP terminal 0; actual wire fixture
wc_job_KMw_Q4uzKyGr1l4n terminal 0.
Rust binary SHA256 9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d
and C binary SHA256 ba2a22a0f75e350009e833d900f8ce1cae2a01a30bbb54c33ae435fe03d928ff
verified before and after execution. Five cases passed (two authorization
denials and three exact DTO responses); private database unchanged, exact
executable arguments and private PostgreSQL Unix-socket-only connections
verified, owned fixture and copied binaries removed. This is scoped canonical
response evidence, not full route contract verification.

## B62 additional canonical GET evidence

All runs below use the same exact-base Rust/C binaries and synthetic,
owned, isolated fixtures described above. These are comparisons of scoped
responses, not independent certification of all authentication, raw ingress,
materialization, or data-domain behaviors.

| Canonical route(s) | Harness | Exact comparisons | Observed differences / limitations |
| --- | --- | ---: | --- |
| GET /api/v1/subtitle/knowledge/items; standalone GET /subtitle/knowledge/items | tests/knowledge_canonical_get_differential.py | 64 | Four rejected pagination query comparisons: both implementations returned 400 for invalid limit or offset, but Rust returned text/plain and C returned application/json. |
| GET /api/v1/render-management/enrollments; GET /api/v1/render-management/executions; GET /api/v1/render-management/executions/{id} (canonical fictional UUID) | tests/render_management_canonical_read_differential.py | 94 | 47 legacy and 47 native-mode comparisons; zero differences in the tested read-only cases. No actual worker or device behavior exercised. |

Knowledge run wc_job_rEMYBPFX16cIZXaC terminal 0: 64 exact and four
explicit known wire-format gaps; private fixture cleanup and process/socket
trace passed. Both binary post-hashes matched.

Render management run wc_job_xNuDT3fQLEPS5CHg terminal 0: 94 exact
status/MIME/typed DTO comparisons, synthetic database snapshots unchanged,
exact application arguments and private PG Unix socket connections, private
fixture ownership and cleanup, and binary SHA fences all verified.

Together with import-presets, these three completed harnesses cover five
canonical route templates, with 163 exact comparisons and four observed
response-format discrepancies in 167 comparisons. This count is not the
number of fully verified V1 contracts; the formal inventory remains unchanged.

## B62 ASR settings canonical GET audit (known differences)

| Canonical route | Harness | Exact comparisons | Observed differences |
| --- | --- | ---: | --- |
| GET /api/v1/subtitle/asr/settings; standalone GET /subtitle/asr/settings | tests/subtitle_asr_settings_actual_get.py | 170 | 24 status/DTO differences: deeply nested synthetic saved JSON (depth 127, 128, 150; known or unknown field) returns Rust 500 but C 200, on both roles and two fixed synthetic environment profiles. MIME was application/json on both. |

The final isolated run wc_job__5jWU3iGeAkBXQ3q completed all 194
comparisons with exit 2 and no stderr. Exit 2 deliberately records
observable divergence: this is a known-failing audit harness, not part of
the normal success suite. Both environment fixtures passed process/socket
trace and cleanup; 54 exact private PG Unix socket connections and eight
failed nscd socket checks were observed. The owned disposable PG was
removed and both binary SHA fences passed. Earlier attempts
wc_job_8sGheN2D-ywYut-Y and wc_job_byui-zvWyK5EebGY ended at fixture
cleanup verification and fixture initialization, respectively; neither is
counted as a completed test. The final test-only harness hardening did
not change the production implementation or the compared specimens.

B62 total: six V1 canonical route templates (with standalone entries
where applicable), 333 exact comparisons and 28 observed differences out
of 361 comparisons. Four templates had no mismatch in the qualified
cases (import-presets and the three render-management reads); knowledge
items and ASR settings retain the above discrepancies. These observations
are separate from full-contract certification, which remains 0/217.

## B63 closure of the 28 B62 canonical GET discrepancies

B63 changes two scoped read paths, without changing the V1 inventory or
claiming full contract verification. Knowledge pagination rejects malformed
canonical integer queries with the original Axum 400 status, plain-text
MIME and field-specific body; defaults and clamping remain unchanged. ASR
settings now apply the original whole-stored-JSON depth boundary (127 open
containers, counting the root) before the existing JSON parser, retaining the
4 MiB cap and existing generic 500 response. The shared legacy ASR settings
read also uses this parser; the hardware-dependent legacy route is not tested.

| Qualified canonical GET | B62 | B63 combined binary | Notes |
| --- | ---: | ---: | --- |
| Knowledge items (API and standalone) | 64 exact / 68 | 122 / 122 exact | All four prior gaps closed; 48 exact pagination rejection comparisons; 54 additional cases total. |
| ASR settings (API and standalone) | 170 exact / 194 | 194 / 194 exact | All 24 prior status/DTO gaps closed; two synthetic environment profiles, whole-Value boundary. |

Individual candidate runs: ASR `wc_job_3h2sAzSs--zmCAZx` terminal 0
(full offline C build and 29 local guard fixtures), `wc_job_Yz4_-W1wESq0Vbe9`
terminal 0 (194 exact); candidate commit `3f1e477fef0b3cb635578137fac66092d8012525`.
Knowledge build `wc_job_eI5uQC9UipQNl5Bz` terminal 0; two fixture initialization
attempts `wc_job_SkbmNU1qNhgdYCkk` and `wc_job_I7e49CbqRcwvq5vZ` terminal 1
before HTTP, excluded. The independently reviewed fixture-only final-PID1
readiness guard corrected initialization; `wc_job_e5DYIhwbQvpdgvSz` terminal 0,
122 exact including 48 pagination errors. Candidate commit
`da18444fdfb0231673ffd64a93534f1c26420c07`.

Both exact reviewed patches were integrated onto base `16d1d5a4` at
`4eac1ece` and `404ff3de0d92bdaaa84b39873d307e5a0ec24881`. Combined offline
Debug build, download progress unit and 217-route audit:
`wc_job_ibHNwD6B_3z2tPjT` terminal 0. Matching exact-source Rust binary SHA256
`9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d` and rebuilt
combined C SHA256
`578c3ba415432ba960a352476ed5238e1769a5bd578ca872070995cae63741c3`.
Combined binary actual wire regressions were run sequentially:
ASR `wc_job_nQkJbigRDRDnQe2F` terminal 0 (194 exact, 54 private PG Unix
socket connects and eight failed nscd checks); knowledge
`wc_job_V2Ee-yKugiquZgKx` terminal 0 (122 exact, 48 pagination errors).
Owned private fixture cleanup, process/socket trace, exact binary post-hashes
and source fences passed on both; no real production DB, model, or account
was used, and no production deployment was performed.

B63 combined binary: **316/316** exact qualified comparisons, zero observed
differences in these two suites. The 28 B62 observed differences are closed
in their repeated cases. The other B62 import-presets/render-management
cases (99 exact) remain prior-binary evidence, not a claimed combined run.
Canonical response qualification remains distinct from complete route
contract verification: 153 implemented, 43 partial, 21 not started,
0/217 contract_verified. No raw-path or alternate ingress behavior is claimed.
