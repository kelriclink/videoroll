# Native SAU import: isolated raw first-hop (source-only)

This independently ports the previous reviewed source branch's bounded
standalone import (<code>8b4d0370</code>, <code>36a8c851</code>) onto the
current main without its unrelated Bilibili recommendation owner or shared
DB-pool changes. It builds an **optional, non-installed, one-attempt**
`vr_sau_h1_import_private` executable:
`VR_WITH_SAU_H1_IMPORT_PRIVATE=ON`, an explicitly reviewed installed
`VR_SAU_LLHTTP_VERSION`, backend libraries, Linux. No build or execution
has taken place in this source wave.

The noninstalled fixture launcher must provide a pre-opened nonblocking exact loopback TCP listener
via `--listener-fd`, an exact disposable root and synthetic marker through
`VR_SAU_IMPORT_FIXTURE_ROOT` and `VR_SAU_IMPORT_FIXTURE_MARKER`. This is
not a production owner mint. This does not extend the normalized LWS production
listener or expose an unqualified credential mutation. The gate requires
`VIDEOROLL_C_SAU_EXTERNAL_CHECKER=true` and
`VIDEOROLL_C_SAU_EXTERNAL_IMPORT=true`; the latter is scoped to the
separate executable. The existing Rust checker must be independently
configured to consume pending native check receipts. No login, browser,
publishing or worker execution is implemented here.

Source comparison: Rust `social_accounts.rs::import_account` normalizes
browser multipart and forwards to the standalone service; the original
frontend `src/web/src/pages/SettingsPublishPage.tsx:173–175` submits trimmed
account_name and uploaded file as FormData on that orchestrator path. The actual
`sau_account_native_v1::router` exposes POST /accounts/{account_id};
`sau_check_native_v1::{enabled,import_account,canonical,name,response,pending,enqueue}`,
`sau_login_native_v1::{lock_name,ensure_not_logging_in}`, and account_busy
define the admission transaction. Storage is the existing accounts,
operation_inbox, publish_jobs schema. Exact raw literal POST
/accounts/{douyin,xiaohongshu,kuaishou}, singleton derived v1 HMAC service
token, no v2 bearer fallback, strict raw framing independent of LWS,
single Content-Length <=2MiB; canonical multipart has named file and
account_name only, no path from filename. Immediate field-order checks,
1MiB JSON cap, known shape / pending receipt and conservative held forms.
Canonical secret is Rust-compatible only for the previously qualified
bounded integer/string/map/array subset; unsupported numbers, alternate
path encodings, BOM/name decoding aliases and more general MIME are held
rather than admitting a potentially non-equivalent credential mutation.

The dedicated libpq connection is opened only at startup, never borrowed
from a generic shared pool. The only currently minted owner is a synthetic
fixture, with exact canonical socket-only URI, no PG* overrides, loopback-only
network namespace, pinned root/PG directory/socket dev/inode/mode/owner and
actual connected Unix peer. Before any account or inbox SQL, a random marker
is read and locked FOR SHARE on this exact mutation transaction. Every wire
operation rechecks current fixture/peer identity; no prior pool marker proof
or externally provided DB is sufficient. Fixed schema-qualified queries use the original
name lock, row lock, login and publish busy checks, duplicate queued
credential check, supersede pending, rotate and enqueue. No application
relation is found through caller search_path; C-collation equality for the
canonical secret. Query/receipt transport is nonblocking within one
15-second monotonic request budget, watches cancellation and disconnect.
COMMIT must produce exact positive command ACK and idle transaction state;
connection retired on all admitted attempts, no reconnect or retry, unknown
commit/committed-held closes without success. Busy response requires ROLLBACK
ACK. No credential/error text reflected; parameter logging explicitly off,
bounded JSON receipt excludes storage_state, canonical/HTTP buffers wiped.
PostgreSQL/server environment and libpq storage remain trusted boundaries.

The separate executable is a non-deployed first-hop source implementation,
not a production replacement. The orchestrator browser proxy
/settings/publish/social/accounts/{platform} still needs a qualified transport
to this role, and continuous service ownership/checker integration plus
Rust/C fixture validation remain incomplete. The ordinary legacy route
inventory is unchanged. Added private fixture source covers auth, strict
multipart, exact queued receipt, duplicate/replay, credential rotation,
busy and rollback against a fresh isolated Postgres; it has **not** run. The fixture checks the exact C binary SHA-256, creates a
fresh uniquely labelled network-none private PG container, pins its exact ID,
bind, root and socket inode, isolates the launcher in a new process group,
checks exact tracer PID/start/argv/namespace, joins/reaps and verifies group
and traced TID absence, and accepts only the pinned executable and private
PG Unix-socket connections (disabled branch must not connect). Positive PG
absence precedes root removal. Any uncertain setup/cleanup retains the
fixture. The fixture does not require a Rust test binary.
