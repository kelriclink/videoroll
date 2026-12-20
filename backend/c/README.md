# VideoRoll C backend

This is the new C implementation area for VideoRoll-owned backend code. It is intentionally separate from `rust/` while behavior is being ported. The React frontend and existing production deployment remain untouched.

The C17 executable now has an HTTP listener, compatibility path normalization, `/health`, `/ready`, admin status/login/setup/logout, a bounded PostgreSQL connection pool, trusted proxy source-IP handling, and separate API/Bilibili/Subtitle/YouTube service roles. Internal service roles use the same derived HMAC credential and route boundary as Rust. The route ledger currently records 43 implemented handlers and 2 partial handlers out of 217; remaining unported API routes return `501` after their required auth check, and service-role business handlers are still being migrated. The retired public GET `/remote/auto/youtube` keeps its `410` response. The registry is an inventory entry until a route's request, response, authorization, database writes, files, and external side effects have been implemented and accepted.

## Native C design rules

- Keep compatibility at the edges: paths, methods, JSON behavior, configuration names, PostgreSQL schema and runtime roles.
- Design internals for C rather than translating Rust files one for one. Use opaque handles, explicit ownership, bounded buffers, and a small number of stable project-owned interfaces.
- Keep socket callbacks short. Dispatch blocking database/media work to bounded workers and return results through the event loop.
- Keep libpq, OpenSSL, and JSON library types inside `src/infra/*`; keep libwebsockets types inside `src/http/*`. Business services must not own `PGconn`, `CURL *`, or parser nodes.
- Use PostgreSQL as the durable queue and preserve lease/fence/outbox rules. Never run Rust and C consumers against the same queue concurrently.
- Keep upstream code out of `src/`. Prefer system packages; vendor only a pinned, licensed source dependency when the deployment package is not suitable.

## Build and run

The contract registry and CLI use only C17 and libc so the inventory can be built before the cloud image has the production development packages installed.

```sh
make
build/videoroll-c contract-audit
build/videoroll-c contract-route GET /tasks/00000000-0000-0000-0000-000000000000
DATABASE_URL=postgresql://user:pass@127.0.0.1/db \
VIDEOROLL_V2_STORAGE_ROOT=/var/lib/videoroll \
VIDEOROLL_V2_INTERNAL_TOKEN=replace-with-at-least-32-bytes \
build/videoroll-c config-check
```

CMake support is included for the full project. The HTTP and PostgreSQL adapters are enabled with `-DVR_WITH_BACKEND_LIBRARIES=ON`; this currently requires PostgreSQL/libpq, libcurl, OpenSSL Crypto, pkg-config, libwebsockets and ICU4C development packages. Media, worker and the rest of the route handlers are still being ported.

To build the API binary with those packages, configure CMake with `-DVR_WITH_BACKEND_LIBRARIES=ON` and run `videoroll-c api`. The internal services run as `videoroll-c service bilibili-publisher`, `videoroll-c service subtitle-service`, and `videoroll-c service youtube-ingest`; `VIDEOROLL_V2_BIND` selects each listener address, as in `deploy/rust-native/run-role.sh`. All roles open PostgreSQL connections using `DATABASE_URL` and never run migrations at startup. `GET /health` and `GET /api/v1/health` keep the Rust response shapes, and API `GET /ready` checks the database connection. Admin status/login/setup/logout use the existing `app_settings`, `auth_login_limits`, and `security_audit_events` tables and preserve the PBKDF2 and cookie formats. Read handlers for task assets, subtitle jobs, dubbing jobs, publish jobs/batches and metadata, playout assets, and converted videos are implemented. The operations alert API lists and filters the canonical `alert_events` table, deduplicates reports by fingerprint, acknowledges/resolves alerts, and scans the latest Rust-owned failed or unknown jobs under a PostgreSQL advisory transaction lock. The AI usage dashboard reads the existing `ai_usage_events` table with status/model aggregates, current price reconstruction and recent windows; pricing GET/PUT writes normalized models to canonical `app_settings` with Unicode whitespace trimming and finite nonnegative rate validation. Storage, review and YouTube settings expose GET/PUT, the YouTube proxy test and authenticated Home scan route are implemented, and remote API settings expose GET/PUT. YouTube source list/create/patch/delete, single-video ingest, and all three scan routes (`POST /youtube/ingest`, `POST /youtube/scan`, `POST /youtube/sources/{source_pk}/scan`, `POST /youtube/sources/{source_pk}/scan/start`) use the existing `youtube_sources` and `ingested_videos` tables; create upserts by source type and ID, resolves direct URLs/IDs and aliases through the configured yt-dlp runtime, and preserves scan history and lease fields. Single-video ingest validates YouTube URL, license and proof URL, creates a compatible task atomically with cross-runtime dedupe, and returns the original 200/201 status split. The asynchronous start route claims the durable lease before returning 202 and dispatches scans to a bounded worker set. Review settings preserve Rust Unicode trimming, character limits and case-insensitive word deduplication through ICU4C; PUT writes the canonical `publish.review.settings` value and invalidates stored task review fingerprints in the same PostgreSQL transaction. YouTube settings GET/PUT keep `youtube.settings`, merge existing scan history and lock fields, normalize proxy and Netscape cookie text, and return cookie summaries without returning credentials. The Home scan uses the same settings row for its renewable lease, reads the saved cookies and proxy, paginates YouTube Browse responses, filters Shorts and duration candidates, deduplicates through `ingested_videos`, then creates compatible task, workflow, operation inbox and workflow event rows. The C secret adapter reads legacy Fernet values with OpenSSL and rewrites them in the existing `dbplain:v1:` format on update; key-file checks follow the Rust ownership, permission and symlink rules. The proxy test accepts only official YouTube/Google HTTPS hosts, honors the configured or request proxy, disables redirects, caps each request at ten seconds, and withholds connection details that could expose proxy credentials. Storage settings preserve the `asset_ttl_days` default/clamp and optional cleanup capabilities; PUT accepts an optional integer, clamps it to 0–3650, and stores the canonical `storage.retention` JSON. The remote API settings GET omits the stored hash, while PUT updates or revokes the PBKDF2 token in the existing `app_settings` row and returns only public settings; the retired GET `/remote/auto/youtube` returns the original `410` detail without admin authentication. Publish metadata reads prefer the bounded `meta/{task_id}/publish_meta.json` file and fall back to `vr2_publish_meta` only when that snapshot is absent. Publish-batch reads retain original receipts and merge the newest actual job per platform/account into existing outcomes. Task list/detail read the existing PostgreSQL task view and remain partial because publish reconciliation is not migrated. All implemented handlers still need request/response comparison against the Rust API before `contract_status` can advance beyond `inventory_only`. Other known catalog routes are guarded and return `501` until their C handler is migrated.

Task list/detail now also recover a missing display title from the newest `metadata_json` asset. The read stays below `VIDEOROLL_V2_STORAGE_ROOT`, rejects symlink path components, and caps metadata reads at the same 64 MiB bound as the Rust reader. These routes remain partial because publish-state reconciliation is not ported yet.

The three internal service roles use a generated exact route allow-list derived from `rust/src/parity.rs` and the Rust service boundary. The 72 catalog routes admitted by those roles are declared adapters. The YouTube source list, create, patch, delete, ingest and scan handlers are implemented; other unported service routes return `501` after the internal token check. Other catalog paths return `404` from the service role after the same credential check.

`contract-audit` remains the progress ledger: C-implemented and contract-verified counts must be treated separately. The current route inventory is pinned to the Rust catalog snapshot and can be refreshed with the contract tools without losing per-route migration state.

## Contract files

- `contracts/legacy_routes.json` is the source-commit snapshot with per-route C migration state.
- `src/contracts/legacy_routes.c` is the generated, dependency-free C registry used by routing and audit tools.
- `tools/update_contracts.py` refreshes the snapshot from the Rust catalog while preserving migration state for unchanged `(service, method, path)` keys.
- `contracts/config_variables.json` inventories historical and current environment variable names without copying sample values.
- `contracts/db_migrations.json` records the current Alembic/SQLx migration order and file hashes; it does not execute DDL.
- `tools/freeze_backend_contracts.py` refreshes the config and migration inventories while preserving per-item C migration decisions.
- `third_party/yyjson/` contains only the pinned upstream parser and license; project-owned JSON lifetime/limit rules stay in `src/infra/json.c`.
