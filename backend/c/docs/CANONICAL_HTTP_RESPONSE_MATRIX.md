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
