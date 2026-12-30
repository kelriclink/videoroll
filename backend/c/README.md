# VideoRoll C backend

This is the new C implementation area for VideoRoll-owned backend code. It is intentionally separate from `rust/` while behavior is being ported. The experimental React preview and its `/api/v2` routes were removed from the source tree. The production deployment and queue ownership have not changed.

The C17 backend exposes the main API, browser gateway, RenderWorker protocol and the standalone Bilibili, Subtitle, YouTube, SAU and Egress roles. The [Rust API audit](docs/RUST_C_API_AUDIT_20261228.md) maps 304 formal Rust HTTP entries to C and lists their execution and configuration requirements. The [migration plan](MIGRATION_PLAN.md) preserves the development history.

Render execution cancellation preserves the Rust transaction and lease rules; requeue is ported for native executions, historical P2 recovery, and the legacy Python path. Native worker claim handles both pinned P2 and ordinary render jobs. The retired public GET `/remote/auto/youtube` keeps its `410` response. The POST route now handles Bearer/PBKDF2 authentication, the original remote request ledger, idempotent replay, cross-runtime YouTube deduplication, and compatible Task/workflow/operation/event creation. Media execution remains assigned to the existing `rust-v2` worker. The registry is an inventory entry until a route's request, response, authorization, database writes, files, and external side effects have been implemented and accepted.

## Resident download worker

Build with `sh backend/c/tools/build-backend.sh`. For an isolated database with the bootstrap and migrations applied, run `backend/c/.deps/cmake-backend/videoroll-c api` and `backend/c/.deps/cmake-backend/videoroll-c download-worker` as separate foreground processes. Use the same `DATABASE_URL`, `VIDEOROLL_V2_STORAGE_ROOT` and `VIDEOROLL_V2_INTERNAL_TOKEN` for both. The downloader and probe use `VIDEOROLL_V2_YT_DLP` and `VIDEOROLL_V2_FFPROBE`. Keep Rust consumers off this queue. Starting the worker allows real downloads when eligible tasks and an external downloader are present.

Each process executes one local ordinary download at a time. The existing database admission logic enforces the shared download limit. The worker checks expired ordinary downloads that have exhausted their attempts, including during global pause. Pause prevents new claims. An empty queue sleeps for three seconds. A failed iteration discards its connection and retries after five seconds. SIGINT and SIGTERM request shutdown after the current iteration. Allow time for active transfers to finish.

Successful ordinary downloads enqueue subtitles. The download process also handles eligible native manual downloads and explicit source recovery. Subtitle execution runs in a separate process. The download process refuses remote rendering, a configured Worker gateway and Index-Echo. It starts explicitly and leaves production deployment and queue ownership unchanged.

The [isolated lifecycle test](tests/download_worker.py) uses the local Docker image `pgvector/pgvector:pg18`, FFmpeg, ffprobe, a fake downloader and a local cover fixture. From the repository root after the default build, run the following command. It needs no Rust executable.

```sh
VIDEOROLL_C_TEST_BINARY="$PWD/backend/c/.deps/cmake-backend/videoroll-c" \
  python3 backend/c/tests/download_worker.py
```

## Resident subtitle and render workers

Run `videoroll-c subtitle-worker` and `videoroll-c render-worker` as separate foreground processes alongside the API and download worker. Use the same isolated database and storage root. Only one runtime should consume each queue. The [subtitle worker](docs/ASR_WORKER.md) can restore verified snapshots, prefer YouTube captions or recognize audio with a configured local or remote engine. The worker directly runs the bundled C OpenVINO and Silero executable and the CUDA Python bridge. Local ASR needs no Rust process. `subtitle-tick TASK_ID WORKFLOW_ID` runs the same stage for a single workflow.

The subtitle worker uses the existing PostgreSQL lease and the historical `subtitle_jobs` record. It can reuse compatible WAV, ASR and translation checkpoints after a failed settlement. YouTube caption preference and fallback, serial and parallel OpenAI, and serial Index have isolated Rust/C comparisons using local fixtures. See the [subtitle worker configuration](docs/ASR_WORKER.md) for engine selection, model paths and translation parallelism. The render worker handles local CPU renders and persistent remote dispatch according to the existing render configuration. Local GPU execution, live ASR and translation providers, dubbing and publication remain open for cutover.

The [C-only pipeline test](tests/native_media_pipeline.py) runs all three workers with FFmpeg, a local downloader fixture, a local Whisper response and disposable PostgreSQL. The [subtitle differential](tests/subtitle_external_tick.py) also accepts `VIDEOROLL_RUST_TEST_BINARY` to compare C and Rust receipts and artifacts.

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

CMake support is included for the full project. The HTTP and PostgreSQL adapters are enabled with `-DVR_WITH_BACKEND_LIBRARIES=ON`; this currently requires PostgreSQL/libpq, libcurl, OpenSSL Crypto, pkg-config, libwebsockets, ICU4C, Expat and libzip development packages (Debian: libexpat1-dev and libzip-dev). Media, worker and the rest of the route handlers are still being ported.

From the repository root, run `sh backend/c/tools/build-backend.sh` for a Ninja Debug build of the backend and ZIP fixture. It uses system libraries by default and writes to `backend/c/.deps/cmake-backend`. Pass a directory as the first argument for a separate build. Set `CMAKE_BUILD_PARALLEL_LEVEL` to override the default of four jobs. The script only builds binaries. It does not run tests, access a database or start a service.

On Debian 13 amd64, the following commands unpack libzip under `backend/c/.deps` without changing system packages. The setup script checks each package hash before extraction. For offline builds, pass a directory containing the official `libzip-dev_1.11.3-2_amd64.deb` file to the script. Include `libzip5_1.11.3-2_amd64.deb` if the matching runtime is absent. The other development libraries still need to be installed.

```sh
libzip_root=$(sh backend/c/tools/unpack-libzip-debian.sh)
VR_LIBZIP_ROOT="$libzip_root" sh backend/c/tools/build-backend.sh backend/c/.deps/cmake-local
```

To build the API binary with those packages, configure CMake with `-DVR_WITH_BACKEND_LIBRARIES=ON` and run `videoroll-c api`. The internal services run as `videoroll-c service bilibili-publisher`, `videoroll-c service subtitle-service`, and `videoroll-c service youtube-ingest`; `VIDEOROLL_V2_BIND` selects each listener address, as in `deploy/rust-native/run-role.sh`. All roles open PostgreSQL connections using `DATABASE_URL` and never run migrations at startup. `GET /health` and `GET /api/v1/health` keep the Rust response shapes, and API `GET /ready` checks the database connection. Admin status/login/setup/logout use the existing `app_settings`, `auth_login_limits`, and `security_audit_events` tables and preserve the PBKDF2 and cookie formats. Read handlers for task assets, subtitle jobs, dubbing jobs, publish jobs/batches and metadata, playout assets, and converted videos are implemented. The operations alert API lists and filters the canonical `alert_events` table, deduplicates reports by fingerprint, acknowledges/resolves alerts, and scans the latest Rust-owned failed or unknown jobs under a PostgreSQL advisory transaction lock. The AI usage dashboard reads the existing `ai_usage_events` table with status/model aggregates, current price reconstruction and recent windows; pricing GET/PUT writes normalized models to canonical `app_settings` with Unicode whitespace trimming and finite nonnegative rate validation. Render connection GET/PUT preserves the `render_worker_connection` setting and rejects non-HTTP(S), credential-bearing, query, or fragment URLs; the YouDub summary returns the latest 12 matching jobs from a 40-row window with queued, running, and failed counts. Render management worker, enrollment, execution-list and execution-detail reads preserve the Python default and optional `rust-v2` filter, live lease counts, device flags, query filters, and native cancel/requeue readiness. Worker PATCH controls and credential revocation preserve runtime scoping and the explicit V1 write gate; Python device toggles update the canonical disabled-device label, while native device scheduling returns the Rust-compatible 409. The public worker protocol endpoint preserves the 180-second `/api/render-workers/v1` lease and 240-second `/render-workers/v1` lease. Enrollment creation and revocation preserve Python/native token formats, token hashing, runtime scoping, and the same write gate. Storage, review and YouTube settings expose GET/PUT, the YouTube proxy test and authenticated Home scan route are implemented, and remote API settings expose GET/PUT. YouTube source list/create/patch/delete, single-video ingest, and all three scan routes (`POST /youtube/ingest`, `POST /youtube/scan`, `POST /youtube/sources/{source_pk}/scan`, `POST /youtube/sources/{source_pk}/scan/start`) use the existing `youtube_sources` and `ingested_videos` tables; create upserts by source type and ID, resolves direct URLs/IDs and aliases through the configured yt-dlp runtime, and preserves scan history and lease fields. Single-video ingest validates YouTube URL, license and proof URL, creates a compatible task atomically with cross-runtime dedupe, and returns the original 200/201 status split. The asynchronous start route claims the durable lease before returning 202 and dispatches scans to a bounded worker set. Review settings preserve Rust Unicode trimming, character limits and case-insensitive word deduplication through ICU4C; PUT writes the canonical `publish.review.settings` value and invalidates stored task review fingerprints in the same PostgreSQL transaction. YouTube settings GET/PUT keep `youtube.settings`, merge existing scan history and lock fields, normalize proxy and Netscape cookie text, and return cookie summaries without returning credentials. The Home scan uses the same settings row for its renewable lease, reads the saved cookies and proxy, paginates YouTube Browse responses, filters Shorts and duration candidates, deduplicates through `ingested_videos`, then creates compatible task, workflow, operation inbox and workflow event rows. The C secret adapter reads legacy Fernet values with OpenSSL and rewrites them in the existing `dbplain:v1:` format on update; key-file checks follow the Rust ownership, permission and symlink rules. The proxy test accepts only official YouTube/Google HTTPS hosts, honors the configured or request proxy, disables redirects, caps each request at ten seconds, and withholds connection details that could expose proxy credentials. Storage settings preserve the `asset_ttl_days` default/clamp and optional cleanup capabilities; PUT accepts an optional integer, clamps it to 0–3650, and stores the canonical `storage.retention` JSON. The remote API settings GET omits the stored hash, while PUT updates or revokes the PBKDF2 token in the existing `app_settings` row and returns only public settings; the retired GET `/remote/auto/youtube` returns the original `410` detail without admin authentication. Publish metadata reads prefer the bounded `meta/{task_id}/publish_meta.json` file and fall back to `vr2_publish_meta` only when that snapshot is absent. Publish-batch reads retain original receipts and merge the newest actual job per platform/account into existing outcomes. Task list/detail read the existing PostgreSQL task view and perform conservative read-time publish-state reconciliation from confirmed receipts, with ownership, ledger, and lock fences matching the Rust behavior. All implemented handlers still need request/response comparison against the Rust API before `contract_status` can advance beyond `inventory_only`. Other known catalog routes are guarded and return `501` until their C handler is migrated.

`GET` and `POST /api/v1/tasks/{task_id}/publish_meta/draft` build drafts from the existing Bilibili default template, saved publish metadata and YouTube metadata asset. POST preserves the Rust `auto`/`default`/`source` modes and request metadata overlay order. Both routes apply source/reprint rules, use the configured title translation provider when needed, and record each translation attempt in `ai_usage_events`. Validate them with `python3 backend/c/tests/publish_draft_read.py` against the disposable PostgreSQL setup.

Task list/detail now also recover a missing display title from the newest `metadata_json` asset. The read stays below `VIDEOROLL_V2_STORAGE_ROOT`, rejects symlink path components, and caps metadata reads at the same 64 MiB bound as the Rust reader. C now performs the conservative publish-state reconciliation for task list/detail reads, so both routes are marked implemented; their contract status stays inventory-only until request/response and behavioral differential checks are complete.

The cached YouTube metadata and download-progress compatibility routes now read through C. Metadata uses the newest `metadata_json` asset and preserves Rust's URL validation, Unicode title trimming, description limit and optional fields. Progress combines the durable V2 download job and telemetry view with the original `app_settings` and `operation_inbox` fallback, including the completed-file size fallback.

The standalone C social publisher provides readiness, public account metadata
and persisted login session status. It uses `DATABASE_URL` and
`INTERNAL_API_SECRET`. Its optional `VIDEOROLL_V2_SAU_BIND` defaults to
`127.0.0.1:18087`. Non-loopback binding requires
`VIDEOROLL_V2_SAU_ALLOW_CONTAINER_BIND=true`. The read endpoints use the
existing HMAC boundary and do not read account credentials. See the SAU sections
below for opt-in admissions. Standalone credential import, account deletion
and browser login execution remain unavailable in C.

The separate C egress gateway serves public GET/HEAD `/health` and internal
POST `/fetch`. Set `INTERNAL_API_SECRET` and optionally `VIDEOROLL_V2_EGRESS_BIND`
(default `127.0.0.1:8020`). Non-loopback binding requires
`VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND=true`. Fetch authenticates before
reading the body, requires unambiguous Content-Length framing, and limits
receipt to 32 KiB and 10 seconds. It validates and pins the destination on
each redirect and bounds DNS work, fetch concurrency and response size.
Disconnect cancels the fetch. The Rust agent research caller has yet to
migrate. The C fetch handler has only been reviewed at source level.

The three internal service roles use a generated exact route allow-list derived from `rust/src/parity.rs` and the Rust service boundary. The 72 catalog routes admitted by those roles are declared adapters. The YouTube source list, create, patch, delete, ingest and scan handlers are implemented; other unported service routes return `501` after the internal token check. Other catalog paths return `404` from the service role after the same credential check.

`contract-audit` remains the progress ledger: C-implemented and contract-verified counts must be treated separately. The current route inventory is pinned to the Rust catalog snapshot and can be refreshed with the contract tools without losing per-route migration state.

The publish platform settings GET/PUT routes now preserve the canonical `publish.platforms` settings entry and Rust's Bilibili default, social opt-in gate, advisory lock, versioned update and response DTO. This does not implement social publishing or account/session management. Run `VIDEOROLL_RUST_TEST_BINARY=/path/to/matching/rust/videoroll-v2 python3 backend/c/tests/publish_platforms_differential.py` with the local `pgvector/pgvector:pg18` image and a full C Debug build; the test creates and removes only its own disposable database container and compares both APIs and stored state. Generic malformed-request response formatting is not fully verified, so the route ledger remains `inventory_only`.

## Explicit worker responsibilities

The full CMake build does not start these responsibilities with the API. Drain
competing owners before selecting a role; these are not a Rust Worker replacement.

- [Worker groups](docs/WORKER_GROUP.md): supervise an explicit list of database residents on Linux, without automatic restarts.
- [Bilibili auto-append](docs/BILI_AUTO_APPEND.md): queue proven native YouDub P2 output after P1 publication. This writes a live intent, not an upload or a dry run.
- [SAU handoff](docs/SOCIAL_HANDOFF.md): single-intent claim and receipt handling, with an offline test adapter only. No production sender.
- [Subscription intake](docs/SUBSCRIPTION_INTAKE_HEARTBEAT.md): renew existing worker leases during deduplication and task creation. This does not start a scanner.

## Contract files

- `contracts/legacy_routes.json` is the source-commit snapshot with per-route C migration state.
- `src/contracts/legacy_routes.c` is the generated, dependency-free C registry used by routing and audit tools.
- `tools/update_contracts.py` refreshes the snapshot from the Rust catalog while preserving migration state for unchanged `(service, method, path)` keys.
- `contracts/config_variables.json` inventories historical and current environment variable names without copying sample values.
- `contracts/db_migrations.json` records the current Alembic/SQLx migration order and file hashes; it does not execute DDL.
- `tools/freeze_backend_contracts.py` refreshes the config and migration inventories while preserving per-item C migration decisions.
- `third_party/yyjson/` contains only the pinned upstream parser and license; project-owned JSON lifetime/limit rules stay in `src/infra/json.c`.

## Subtitle jobs

`POST /subtitle/jobs` accepts the original standalone manual and automatic profile requests, ordinary legacy resume, selective retranslation, and explicit `after_render` publication admission. It returns the original active Python job when one exists, before checking for a current raw asset. Otherwise it creates or reuses a native subtitle stage on the existing workflow and inbox tables. Resume verifies the prior request, exact asset digests and content-addressed cue snapshots before scheduling. Selective retranslation pins a confirmed native translated snapshot, validates both aligned cue arrays and the SRT asset, canonicalizes the selected 1-based indices, and resolves the inherited OpenAI or Index provider before admission. Explicit `after_render` admission requires all three native-only/mixed/SAU opt-in settings, validates requested targets and metadata, pins the raw video key and SHA-256, and stores the original publication payload without creating publication rows. The compatibility API routes `/tasks/{task_id}/actions/subtitle`, `/tasks/{task_id}/actions/subtitle_resume`, and `/tasks/{task_id}/actions/subtitle_retranslate` use C admission and enqueue a durable subtitle stage. `GET /subtitle/jobs/{job_id}` reads either job format and returns the task’s subtitle artifacts. These routes are available on the compatibility API; `/subtitle/jobs` and its lookup are also available on the authenticated subtitle service. C still queues stages for the existing Rust subtitle executor, which performs subtitle processing, rendering, and explicit after-render dispatch; this route therefore remains `partial` in the migration ledger.

With the disposable database setup below, run `videoroll-c service subtitle-service` on `127.0.0.1:18081` alongside the API. Set `INTERNAL_API_SECRET` for the service, then run `python3 backend/c/tests/subtitle_jobs.py` with that secret, the test storage root and the API test token.

## Read-only standalone admission

`standalone-preflight [--startup]` checks the Rust standalone deployment contract, not whether this C binary can replace every role. It requires a full CMake build, normal configuration, `VIDEOROLL_V2_STANDALONE=true` and `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`. No legacy forwarding, gateway or browser outbox is permitted. It neither migrates the schema nor starts a service. CMake embeds SQLx migration versions and SHA-384 checksums from the repository SQL sources. Missing, unsuccessful, changed or unknown migrations block admission before querying business tables. An unreadable or oversized ledger (>4096 rows) fails without a verdict.

The default cutover check includes uncertain publications and every unresolved delivery. `--startup` instead allows quarantined native deliveries and uncertain publications during steady-state boot. Both check historical owners, workflows, operations, render executions, database collation, the absolute storage directory, internal service secret and required SAU configuration. A single repeatable-read, read-only transaction covers all database evidence. A negative report exits 1. `ready` is not a substitute for historical clone testing, exclusive queue ownership, shutdown confirmation, runtime qualification or rollback rehearsal.

For synthetic PG18 validation use the same command as the offline outbox fixture below, substituting `standalone_preflight_isolated.py` for `outbox_adopt_isolated.py`.

## Offline outbox transition

`outbox-audit [--require-ready]` is read-only and only needs `DATABASE_URL`. It reports delivery state, **not** safe cutover or platform success. `outbox-adopt --quiesced [--sau-ready]` is a separate **write** command; never invoked on startup. Use the full CMake build and normal backend configuration with exactly `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`. Disable legacy forwarding, publishing and browser outbox. Before considering adoption, rehearse on an authorized clone, back up the ledger, drain all queues, stop all old and new producers and consumers and prevent automatic restart. The flag is an operator assertion; NOWAIT locks cannot prove quiescence.

Under six table locks in one transaction, only untouched legacy batch cleanup and completion events with the exact original identity, payload and state become native pending. `--sau-ready` additionally asserts a separately qualified native SAU executor for this database; it is **not** a service probe or permission to dispatch. Only eligible never-started SAU events acquire a pending inbox under their original operation key. No new outbox event, broker send, file access or platform call. As an extra precaution beyond Rust adoption, C retains rows with event heartbeat or last error, SAU job heartbeat or nonempty BVID/AID. C also rejects the legacy browser outbox flag outside standalone mode. Reconcile exceptions manually.

Statements are bounded to 15 s and lock waits to 500 ms. A nonzero exit can indicate rollback, unconfirmed COMMIT, or a committed transaction followed by audit/output failure. Keep all owners stopped, inspect events and inbox by original key and rerun the read-only audit; never blindly retry or mint replacement events. Audit readiness alone is not permission to start workers.

Offline verification (cached, network-disabled PG18 and synthetic rows only): `parent=$(readlink /proc/self/ns/net); unshare -mn --propagation private python3 -B backend/c/tests/outbox_adopt_isolated.py --parent-netns "$parent" --c "$full/videoroll-c" --minimal "$minimal/videoroll-c" --rust "$rust_binary"`.

## Worker regression

Use a disposable pgvector/pgvector:pg18 container named videoroll-worker-test with the postgres database and user. Load rust/tests/bootstrap_legacy_for_integration.sql followed by rust/migrations/*.sql in order. Point the local C API on 127.0.0.1:18080 at that database. Enable VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL=true and disable native management. Run `python3 backend/c/tests/render_worker.py` with the same test `DATABASE_URL`, `VIDEOROLL_V2_STORAGE_ROOT`, `ADMIN_BOOTSTRAP_SECRET` and `VIDEOROLL_V2_INTERNAL_TOKEN` as the API. Set `VIDEOROLL_C_TEST_BINARY` if the binary is outside `backend/c/.deps/cmake-build/`. The script checks native and legacy output receipt probes, native full-file and ranged artifact downloads, task asset download/stream MIME and Range behavior, guarded task asset deletion, dubbing history reads, multipart upload, completion and failure callbacks, retry and stop handling, runtime profiles, subtitle input selection, and render recovery. It leaves fixture rows in the test container.

Run `backend/c/tests/historical_p2_render.py` against the same disposable database with `DATABASE_URL` and `VIDEOROLL_V2_STORAGE_ROOT` set. It starts a separate C API with the required native-only gates, then verifies historical requeue, successful audio+video encoding, idempotent completed requeue, and failed settlement for corrupt pinned subtitle evidence. Set `VIDEOROLL_C_TEST_RESIDENT=1` to also exercise the resident worker against generated media, including the actual 10-second cadence, 30-second lease renewal, signal drain, FFmpeg/ffprobe process-group shutdown, and no replay after interruption. Use `VIDEOROLL_C_TEST_POSTGRES` for a uniquely named disposable container.

Run `backend/c/tests/remote_auto_youtube.py` against the same disposable database with `DATABASE_URL` and `VIDEOROLL_C_TEST_BINARY` set. It starts a separate C API and verifies remote token auth, input validation order, the original request hash and ledger, task/workflow/operation/event writes, replay, deduplication, concurrency, token rotation, and quota behavior.

`videoroll-c download-reuse TASK_ID WORKFLOW_ID` settles a selected pending manual download when it already has a registered raw video in the task's `raw/` or `v2/raw/` directory. It checks the saved digest and size, probes MP4/MOV or Matroska/WebM media, and writes the duration, workflow receipt and native storage reference in one transaction. Run `backend/c/tests/download_reuse.py` against the disposable database with `VIDEOROLL_C_TEST_BINARY` set. C also has the Rust-compatible yt-dlp progress protocol parser and lease-fenced task progress update; run `vr_download_progress_test` after the CMake build to check the progress aggregation cases and `backend/c/tests/download_progress_db.py` with `VIDEOROLL_PROGRESS_TEST_BINARY` to check live and expired lease writes. The synchronous YouTube action now runs the bounded yt-dlp supervisor, backend fallback and media probe in C, then registers the raw object/asset and settles its task, job and workflow. The separate enqueue route still hands its queued work to the Rust Worker.

Native Worker claim now leases pinned `dub_burn_in` jobs and ordinary render jobs with frozen render profiles and HTTP artifact manifests. It resolves the current task input, prepared/current subtitle assets, and soft subtitle mode, validates current subtitle receipts and prepared ASS digests, then verifies artifact files and fills missing size/SHA metadata. For legacy automatic and standalone subtitle runtime profiles, it also applies the Rust defaults, codec/preset/CRF normalization, and workflow `render` overrides before selecting burn-in, soft-subtitle, or noop mode. For `subtitle_resume_plan`, it requires the plan to match the successful subtitle receipt, checks the pinned raw video's recorded and actual digest, and uses that original input even when a newer raw asset exists. For explicit after-render publishing, it requires the pinned original raw asset to remain the latest raw asset with matching recorded and actual digest, then requires the current generation's successful subtitle receipt and its canonical subtitle assets. Artifact download now enforces worker ownership and live leases, safely opens files beneath the storage root, supports the Rust single-range rules, and streams large files in bounded chunks. Output receipt probing now checks native and legacy fences and returns the same respective asset fields. Output upload now parses multipart incrementally, streams up to the Rust 256 GiB limit to a same-directory temporary file, computes SHA-256 while receiving, validates media with the configured `ffprobe`, and commits its storage ledger, asset row, and execution receipt under the Rust parent-lock order. The native failure callback now preserves Rust retry, lease-stop acknowledgement, terminal workflow/task failure, audit-event, and repeated-error queue-pause behavior. The native completion callback now checks and stores the exact upload/noop receipt, registers pinned noop output safely, replays completed receipts, settles P2 dubbing evidence, and advances the durable workflow under the Rust lock order. The following Rust publish stage still validates the generation's render receipt and admits the explicit native publication batch.

`videoroll-c render-tick` runs one native remote render recovery pass using the same database and storage configuration as the API. It releases expired paused and canceled slots, resumes eligible paused executions, verifies up to four committed uploads, records failure for exhausted attempts, and settles completed or failed receipts. Its stdout remains `settled render receipts: N`.

`videoroll-c render-receipt-worker` is the explicit foreground role for the same sweep. It runs immediately, then on a five-second monotonic grid: an overrun can cause one immediate sweep, but missed periods are not replayed. SIGTERM/SIGINT stop between units; a blocked child is killed after three seconds of grace. A sweep has a five-minute limit before the same grace period, and its PostgreSQL sessions use 30-second statement and idle-transaction timeouts. Very slow storage or database queries may defer a receipt; check the durable execution and job before reconciling if a connection or process stopped during commit.

**Use one owner only.** Do not start this role alongside Rust render receipt recovery, another C instance of this role, or scheduled/manual `render-tick` runs. The Rust outbox dispatcher also runs publication batch settlement: preserve that responsibility separately before disabling its render tick or switching owners. Neither `api` nor any feature flag starts this role. It does not launch renders or handle publication, outbox audit/adopt, or the separate `historical-p2-tick` recovery below.

`videoroll-c bili-p2-reconcile-tick` is a separate one-shot, database-only pass (backend libraries, normal backend configuration and `VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true`). Use a single owner after draining Rust P2 and subtitle workers. Neither the API nor worker maintenance schedules it. It does **not** run Rust P2 processing, claim jobs, submit subtitles, upload, edit, retry or release P2 media. The historical rendering commands below are unrelated.

As in Rust `bili_p2::reconcile_stale`, it first considers at most 30 published P2s in finish order. For an eligible one-part sync it retains the matching live dubbing SRT and optional owned timeline atomically with extending the sync to two parts; P1 track proofs and receipts remain intact. A submitted sync becomes pending for a separate subtitle owner; pending/retry states stay as-is. Then it marks only uploading/submitting claims older than 30 minutes unknown (including historical appends), for manual verification. A confirmed subtitle rollback defers the remaining subtitles but still allows the stale sweep. Incomplete passes exit nonzero; an unconfirmed commit or rollback stops the tick without replay. Inspect the durable operation and reference rows before any further action. `tests/bili_p2_reconcile_tick.py` exercises this command on private PG18.

`bili-p2-reconcile-worker` explicitly repeats just that database pass immediately and every 15 seconds on a monotonic grid. Like the Rust timer it catches up missed slots, but exits nonzero on **any** setup or pass failure instead of automatic retry. Reconcile before restarting; exclude manual ticks and other owners. SIGINT/TERM interrupts idle waits, lets an in-flight unit finish and stops before another subtitle or expiry sweep. Queries have a 10-second statement timeout, not a hard whole-process deadline. This does not schedule the separate upload/submission or subtitle processing steps.

`videoroll-c bili-subtitle-reconcile-tick` runs only the database maintenance preceding the Rust subtitle claim. It needs backend libraries, normal backend configuration, `VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true` and `VIDEOROLL_V2_BILIBILI_SUBTITLES` not `false` or `0`. The JSON boolean `bilibili.publish.subtitle_sync_enabled=false` disables the whole pass. As in Rust, queue pause gates claims, not maintenance. This command **never claims, uploads, submits, resolves an unknown result or publishes**. No API, default worker or timer starts it implicitly. Each write transaction takes a SHARE lock on app_settings, including when a disable row is absent. This can delay unrelated settings writers.

Expired `submitting` becomes `unknown` for manual verification; expired `running` becomes `retry` in 60 seconds. The same transaction releases only `bilibili_subtitle` / `native_srt` references after the locked seven-day reference deadline, regardless of sync state. It does not delete objects or clear submission evidence. Then up to 30 most recently finished native publish candidates are considered, one transaction each. `recovered` counts only new **pending** syncs (due in 120 seconds), with live SRT and optional owned sibling `segments.json` pinned. Per-job `bilibili.subtitle_sync.<publish-stage-id>.enabled=false` suppresses recovery.

Recovery intentionally accepts only confirmed success receipts and literal native `v2/sub/<task UUID>/<job UUID>/subtitle.srt` paths for both latest and selected assets. `skipped` includes disabled, changed, missing, invalid, no-speech and unsupported candidates; they may recur and fill the 30-row window. Original-layout assets require separate file verification and registration. This is **not** a replacement for the network worker or a way to clear that backlog.

`bili-subtitle-reconcile-worker` runs the same pass immediately and on the Rust 45-second monotonic grid with catch-up. Use one owner only after draining Rust and other subtitle/P2 passes. SIGINT/TERM drains the current transaction; SQL statements have a 10-second timeout. Failure or unconfirmed commit/rollback stops the role without replay; inspect the durable operation and references before restarting. `tests/bili_subtitle_reconcile_tick.py` exercises both commands on private PG18.

`videoroll-c historical-p2-tick` runs one durable historical P2 recovery pass. It uses the existing PostgreSQL operation inbox and asset tables, renews the 180-second lease while FFmpeg runs, checks pinned input digests, and records the output asset and completion receipt. Its one-shot status line and exit behavior remain unchanged.

`videoroll-c historical-p2-worker` runs the same durable lane immediately, then on a monotonic 10-second schedule. Each tick processes at most one operation; an overdue tick skips the intervening slots instead of replaying them. The worker uses a fresh two-connection PostgreSQL pool per tick and renews the operation, render and dubbing leases together every 30 seconds during media processing. Both commands honor workflow global pause and the existing gate: `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`, `VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE=true` or `1`, and no enabled `VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL`.

Send SIGTERM or SIGINT to the worker parent to stop taking new claims. An already-started encoder can finish, verify and settle during a five-second cooperative drain window (from the first observation of the signal). An interrupted attempt is not written as an encoding failure. At the deadline the worker sends SIGKILL to its media subprocess group, reaps the direct child, and removes only its own token-specific partial output. The durable lease stays in place. The existing C expiry path can later mark that attempt failed with `historical P2 worker lease expired`; it does not re-encode an expired running row. An unconfirmed claim, heartbeat or settlement is not retried by the worker, and a final token-specific file left after a rename/commit error is retained for reconciliation. The drain is not a hard process deadline for synchronous PostgreSQL connections/statements, uninterruptible file I/O or kernel waits: resident transactions set a three-second PostgreSQL statement timeout, and the supervisor should enforce a longer overall deadline and clean up all descendants. Signal only the parent if you want the drain; a signal broadcast to the whole service can interrupt FFmpeg earlier.

**Cutover:** stop the Rust historical P2 timer’s owner (and any scheduled one-shot C consumer) and let it drain before starting this C role. Check the durable lane for unresolved running leases and final files before switching, and never run the Rust timer, scheduled one-shots and this resident role concurrently. Reverse the drain/check procedure to roll back. No Rust timer, deploy unit, schema, or gate changes are made here; this role executes the previously supported C historical render path, not broader historical recovery or publication.

The canonical authenticated `POST /api/v1/tasks/{task_id}/publish_jobs/{publish_job_id}/append_p2` completes the Bilibili P2 **durable admission/receipt handler**. For native work it proves the confirmed P1 stage, same-task YouDub/current input and SRT, live object and asset; recognized foreign namespaces are refused, valid ambiguous native keys still need exact database ownership, and original-layout output is verified through a pinned no-follow regular-file descriptor, SHA-256/size, live registry and transactional task reference/retention. Active replay rolls back provisional pin changes, while new admission or an accepted failed-intent retry commits them. Historical P1/P2 admission remains under the original existing native-only triple gate: require Rust-owned published task, default account, confirmed one-part web receipt, settled legacy delivery, exact historical render/recovery/asset/registry proof and archive lock; preserve typed proof/title identity, original public dubbing UUID versus recovery-row DB reference, and nullable active replay attempt. Historical admission reads metadata/evidence only, not media files. It writes only the original operation ledger and storage reference; actual uploading/editing, Worker execution and historical media execution are separate and not qualified here. The existing shared C deferred-job capacity of two remains: overload explicitly returns 503 `workdir scanner busy`, not a successful or Rust-equivalent response, and a subsequent retry is idempotent. The isolated actual Rust/C test `tests/bilibili_historical_p2_admission_differential.py` uses pinned matching binaries, disposable Unix-socket PostgreSQL, private network/mount namespaces and tiny synthetic native proof markers; use the reviewed fixture invocation, never a live database or Worker. The modern fixture supersedes the retired standalone `tests/bilibili_p2_admission_differential.py` runner (its pinned seed helpers remain, and direct execution exits with an explicit redirect). It includes native request/guard, retry replacement, archive race and immediate/deferred rollback regression groups; generic C typed rejection text and the optional legacy 16-way stress remain holds, not exact-wire claims. Inventory is implemented for the admission handler only; raw ingress and full contract verification remain held.

Task asset download and stream share Rust's single-asset behavior: C verifies the asset belongs to the task, opens storage through the no-follow storage-root adapter, supports one byte range (including suffix ranges), and preserves MIME, `Accept-Ranges`, `Content-Range`, `Cache-Control: private, no-store`, and `nosniff`. The dubbing-history route now dispatches under its catalog handler name; its SQL emits the same nested P2 key fields as Rust.

Task asset deletion matches the V1 Rust route: it accepts only Rust-owned `video_final` assets on `v2/` storage, blocks unfinished workflows and unresolved publication operations, removes the asset/subtitle/playout metadata in one PostgreSQL transaction, and requests deferred object collection only when no asset shares the storage key. It does not remove the physical file because ffplayout may still be using its destination.

Task asset `POST /api/v1/tasks/{task_id}/assets/{asset_id}/playout` imports the owned `video_final` into the configured `VIDEOROLL_V2_PLAYOUT_ROOT`. It preserves Python-era links and Rust filename/collision rules, writes the existing `playout_asset_links` record, registers the source object reference, and verifies the destination SHA-256 after a no-overwrite hardlink or atomic copy. Run `backend/c/tests/task_playout.py` against the disposable PostgreSQL container with the C API running and `VIDEOROLL_V2_STORAGE_ROOT`, `VIDEOROLL_V2_PLAYOUT_ROOT`, and `VIDEOROLL_V2_INTERNAL_TOKEN` set.

Task cover and local video uploads use incremental multipart parsing and write the file stream to a locked temporary file beneath the task storage directory. Video uploads preserve the local-task gate, supported extension checks, 80 GiB limit, `ffprobe` validation and CREATED→INGESTED transition. Cover uploads detect JPEG/PNG/WebP from file contents, enforce the 50 MiB upload and canonical output limits, validate dimensions, and use the configured FFmpeg encoder to produce one canonical frame. Both routes write the existing asset/storage tables and preserve the Rust response status and DTO. `backend/c/tests/task_upload.py` exercises both routes against the disposable PostgreSQL container with the C API running.

Task `POST /api/v1/tasks/{task_id}/actions/stop` and `/resume` preserve the Rust checkpoint contract. C locks the task and task-control ledgers, fences unresolved publishing/external work, pauses the single current native workflow without advancing its generation, preserves render lease evidence, and records cancellation intent for reversible historical Hatchet runs without changing `runtime_owner`. Resume restores the saved status or maps a paused FAILED task back to the current native stage checkpoint. The returned task uses the original visible-task response view without invoking read-time publish reconciliation. `backend/c/tests/task_control.py` verifies isolated HTTP/PostgreSQL transitions and the shared publish blocker path.

Task `POST /api/v1/tasks/actions/stop_all` and `/resume_stopped` select and lock matching tasks in UUID order in one transaction, reject more than 1000 matches, and keep the Rust response counts. Stop-all includes FAILED tasks only while subtitle/render jobs or a current native reversible job remain live. Business conflicts skip only that task; database errors roll back the whole batch. Both routes share the single-task fences and ledger lock order. `backend/c/tests/task_bulk_control.py` checks failed-live admission, historical and native workflow behavior, skipped conflicts, the 1000-task cap, transaction rollback, and `NOWAIT` contention.

Task `POST /api/v1/tasks` creates local upload tasks and manual YouTube tasks. It preserves license/proof URL validation, clamps priority to `[-100,100]`, stores Rust ownership/origin fields, canonicalizes YouTube URLs, and deduplicates through the existing advisory lock and `ingested_videos` unique key. Existing Python-owned YouTube sources return the Rust conflict response; duplicates of Rust-owned tasks return the existing `TaskRead` with status 200. Local tasks return 201, default `created_by` to `web`, and keep source URLs empty. `backend/c/tests/task_create.py` exercises validation, DTO/schema writes, concurrent duplicate creation, and `/youtube/ingest` helper regression against a disposable PostgreSQL database.

`POST /api/v1/tasks/actions/resume_failed_recent` resumes eligible Rust-owned failures within the requested window. Native workflows receive a new generation only after task/ledger snapshots, leases, publication blockers, and stage eligibility pass; historical YouTube subtitle recovery verifies the original request, raw asset digest, and checkpoint before continuing. Unsafe or unsupported candidates are reported as skipped. Run `backend/c/tests/task_resume_recent.py` against the disposable PostgreSQL setup with the API binary configured for that database.

`POST /api/v1/tasks/{task_id}/actions/youtube_download_enqueue` applies the original YouTube/terminal-state and historical Python lease checks, returns idempotent queued/completed receipts, and creates a download-only workflow with the original four-attempt policy. The admission endpoint is implemented and has actual isolated Rust/C HTTP and ledger differential coverage; yt-dlp execution and worker retry/settlement still belong to the separately tracked Rust Worker migration. Full contract/production ingress verification remains pending. See [B70 enqueue admission](YOUTUBE_ENQUEUE_ADMISSION.md) for exact evidence, the invalid-database timestamp safety hold and the isolated test recipe.

`POST /api/v1/tasks/{task_id}/actions/youtube_download` validates the historical Python lease and download receipt fences. When a nonempty raw video already exists, it returns the original metadata/raw/optional-cover response and reuses the C metadata fetch/cache path. When the raw file is missing and no active receipt explains the state, C now creates a download-only workflow, claims a fenced lease, runs yt-dlp through the Rust-compatible backend fallback policy, probes the completed video, registers the raw storage object and task asset, and settles the job/workflow before returning the existing response DTO. Metadata is still extracted through the existing C yt-dlp metadata/cache path and cover remains optional. Both download endpoints now also admit a proven missing-source recovery generation with the original asset receipt, task/publication fences, safe path checks, GC fences and disabled publish/dubbing; The scoped C command `videoroll-c download-recovery-checkpoint TASK_ID WORKFLOW_ID` can now claim and settle a proven existing/recovered source or a completed canonical generation-specific source checkpoint: it checks the original proof, media hash/size and duration, protects active leases, GC and publication boundaries, uses a no-replace hard link and preserves the original asset and historical receipt. The conservative checkpoint command does not consume an attempt for invalid preflight evidence. The explicitly scoped C Worker command `videoroll-c download-recovery-tick TASK_ID WORKFLOW_ID` claims a completed checkpoint, preserves the old raw asset, records retries/exhaustion and the shared repeated-error circuit breaker, and refunds the attempt on a cooperative global pause during verification. The scoped `videoroll-c download-recovery-run TASK_ID WORKFLOW_ID` can also acquire a missing checkpoint with the existing yt-dlp process supervisor under that same lease, reusing completed backend directories, pausing/killing the child cooperatively, and verifying the exact historical hash and size before a no-replace restoration. Downloaded `source.info.json` is now identity-checked; absent/truncated sidecars use metadata-only extraction and optional fetch failure retains existing metadata. C commits the repaired sidecar digest/size, task reference, metadata asset and original `youtube_video_meta` snapshot alongside the fenced raw receipt. The original metadata GET/POST view remains bounded. See `backend/c/tests/downloaded_metadata_differential.py` for real Rust/C sidecar, fallback, persistence and race tests. Scoped source recovery also selects and downloads the original thumbnail through the configured proxy, validates every redirect, bounds bytes, converts to the original 1146×717 JPEG, checks pause and lease during fetch/conversion, deduplicates by task and SHA, and registers the cover object, task reference and asset in the fenced raw transaction. An unavailable cover preserves the previous cover and verified media; rollback cleans up uncommitted cover files. See `backend/c/tests/downloaded_cover_differential.py` for isolated Rust/C cover selection, conversion, persistence and failure tests. C intentionally disallows credentials and arbitrary non-image demuxers in thumbnail URLs/inputs. Scoped metadata-only extraction now uses the native lease during capture and process exit, with cooperative pause, 30-second heartbeats, separate read and exit deadlines and a dedicated process group cleaned up on interruption. Metadata identity uses the original duplicate-last JSON semantics. Scoped recovery also checks the pause gate and renews its lease during chunked SHA-256 reads and the bounded 30-second ffprobe subprocess, including generation and backend candidate discovery. A paused or stale Worker cannot treat cancellation as an invalid candidate and start a transfer. Manual/no-pause probe callers retain their original behavior. A single blocking filesystem read cannot itself be interrupted by this cooperative guard. Typed I/O/network deferral and the general Worker loop remain incomplete. A normal queued workflow still uses the Rust Worker. Run `VIDEOROLL_RUST_TEST_BINARY=/path/to/matching/rust/videoroll-v2 python3 backend/c/tests/source_recovery_differential.py` with the local pg18 image for the isolated full-schema Rust/C admission, hash-restoration, Worker retry/auto-pause and actual in-flight pause differential test. The synchronous download route remains partial until the C Worker and full contract comparison are implemented. Run `backend/c/tests/task_youtube_download.py` against a disposable PostgreSQL clone; it starts the C API and uses offline fake yt-dlp/ffprobe programs.

The C download runtime has a scoped manual-download claim and lease heartbeat, plus a bounded yt-dlp process runner. The runner uses the Rust transport/extractor/cookie/proxy and progress-template arguments, parses bounded output, renews the lease, and writes progress under the current lease token. The C service applies parallel/native and format-client fallback, safely locates or creates backend directories under the configured storage root, and accepts a result only after ffprobe reports a video stream and duration. The synchronous action stores the raw file digest and size, registers the storage object/reference and `video_raw` asset, and settles task/job/workflow state transactionally on success or terminal extractor failure. `backend/c/tests/download_attempt.py` verifies fallback, output probing and PostgreSQL progress writes with offline yt-dlp/ffprobe stand-ins; `backend/c/tests/download_lease.py` exercises claim policy on an isolated PostgreSQL clone. The YouTube action test also checks successful and failed workflow settlement. Live-network yt-dlp/aria2 runs and full Rust↔C response parity are not covered by these tests.


### Periodic worker maintenance

`videoroll-c worker-maintenance` runs the Rust Worker’s four DB-only maintenance stages in order: requeue expired subtitle leases, reclaim paused media leases, reconcile exhausted jobs, and reap stale native subtitle translation traces. It runs immediately, then every 60 seconds on a monotonic clock, skipping missed slots. Each tick uses a fresh database connection. If connecting fails, it retries after five seconds; a failed stage does not cause its write to be immediately replayed. SIGTERM and SIGINT stop new stages and wake idle waits; an in-flight database call must return before the process can exit. The role adds no config or schema and does not run startup recovery, publish, delete files, or claim media jobs. Do not run it as a second maintenance scheduler against the same database during cutover.

`videoroll-c worker-maintenance-tick` remains the one-shot entry: it attempts all four independent stages, reports changed-row counts (including zero), and returns nonzero if any stage fails. The same SQL retains the original trace checks, 100-row limit, and `SKIP LOCKED`.

`videoroll-c worker-maintenance-with-reboot-recovery` is the explicit C startup role for these two responsibilities only. A supervisor may select it **in place of**, not alongside, the old maintenance role: first stop and drain the Rust Worker and any competing reboot-recovery or maintenance owner for the same database, prevent their automatic restart, and order new local claimers after the startup recovery result. There is no shared Rust/C process interlock; exclusive ownership, correct local topology, and a trusted host/boot identity mount are deployment preconditions. If the Rust Worker still owns startup, do not select this role or run its separate recovery command alongside it. This repository does not switch any supervisor or deploy the role; it is not a replacement for other Rust Worker responsibilities.

On the first usable DB connection, before the first ordinary maintenance round, the role runs the same previous-boot recovery as the one-shot command. A remote renderer or nonblank gateway bypasses only recovery, not the four existing maintenance stages. A recovery error is logged and maintenance continues, as in Rust; recovery is not retried by the 60-second loop, even after reconnect, and earlier committed refunds are not rolled back. A new process start can retry still-eligible leases without refunding those already recovered. The ordinary maintenance role, maintenance tick, API, and other resident roles do not run it.

`tests/worker_maintenance_differential.py` compares the one-shot command with Rust on disposable PostgreSQL. `tests/worker_maintenance_resident.py` exercises the resident process in a private network namespace (`parent_netns=$(readlink /proc/self/ns/net); unshare -mn --propagation private python3 -B backend/c/tests/worker_maintenance_resident.py --parent-netns "$parent_netns" --c /path/to/videoroll-c`).
Use the same private-network invocation with `tests/worker_reboot_startup.py` to exercise the combined startup role against PostgreSQL 18 with synthetic leases.

### Abandoned upload cleanup

`videoroll-c abandoned-upload-gc-tick` runs one filesystem-only sweep and prints the number unlinked. `abandoned-upload-gc` runs it immediately, then checks a monotonic deadline every 300 seconds. Each attempt, including a failed one, sets the next deadline to its start plus 3,600 seconds. A late attempt can therefore move the next sweep to a later five-minute slot. SIGINT/SIGTERM wake the idle wait and stop further removals after an in-flight operation. Neither command opens a database, runs other maintenance, or starts automatically.

Only `v2/artifacts/<UUID>/<UUID>.vr2-upload.partial` is eligible: a regular, single-link file with mtime strictly older than 24 hours. The collector takes a nonblocking exclusive `flock`, rechecks age, ownership, directory chain and device/inode, and holds the lock through unlink. At most 500 successful removals per sweep; the number of entries inspected is not capped. Missing `v2` or `artifacts` is an empty sweep. It never cleans completed files, cover uploads, remote render `.uploading` files, Python partials, resumable downloads, workdirs or generic storage objects.

Use a trusted, absolute `VIDEOROLL_V2_STORAGE_ROOT` (no empty or dot components), with Linux `openat2` and local `flock` semantics. Symlinks, nested mounts, foreign effective-UID ownership or group/world write access from the root down are refused or skipped. Namespace integrity is a precondition: there is no atomic compare-and-unlink or shared Rust/C process interlock. Drain the Rust Worker and any older C upload writers first, prevent their restart, and run only one cleanup owner. The matching C manual video writer now keeps the lock through probe and rename or abort.

Offline check: in a CMake backend-libraries build, build targets `videoroll-c` and `abandoned-upload-offline`, then run `python3 -B backend/c/tests/abandoned_upload_gc.py /path/to/build`. The latter target is a private, noninstalled probe/clock/fault fixture. The test generates its own temporary roots and ignores any configured storage or database.

### Terminal storage retention (ledger only)

`storage-retention-tick` reconciles up to 50 failed/canceled and then 50 published V2 workflows, oldest first per page. `storage-retention-worker` runs this immediately and every 300 seconds, using the C resident skip policy rather than replaying missed sweeps. SIGINT/TERM stops further work and rolls back a pending release at the next safe boundary. Already sent SQL, including COMMIT, may finish. No file paths are opened, no object or directory is deleted, and the generic Cleanup WorkItem owner remains disabled. No API or deployment selects this role.

The existing `FAILED_TASK_RESOURCE_RETENTION_HOURS` defaults to 48, clamped to 1–87600. Published and canceled tasks require a positive JSON integer `storage.retention.asset_ttl_days` (max 3650); a saved cancellation checkpoint is never disposable. Task/flow locks, current policy, active jobs, sidecar/publication evidence and current-target batch completion (24h for published) guard the removal of verified task/workflow references. The same transaction extends live-object retention by at least one hour, preserves manual holds, schedules four workdirs and records `storage.cleanup_scheduled`. Unverified keys remain referenced. On an uncertain commit stop the pass and rediscover using the original workflow and event, never a replacement job.

Use a sole owner after draining Rust and excluding competing maintenance, claimers and collectors. Compared with Rust, this role requires Rust-owned tasks, finite task timestamps, typed publish proof on failed cleanup, recognized task-owned native keys and exact original-layout evidence. Busy/oversized ledgers (4096 rows per guarded relation or reference page), deleting objects/workdirs and ambiguous batches can defer a workflow. A blocked first page may delay later candidates. SQL has a 250 ms lock and 3 s statement timeout; a DB error ends the pass, not a whole-process time bound. Verify in the same private namespace as maintenance with `tests/storage_retention_isolated.py`; the fixture exercises immediate startup, not a five-minute wait.

### Social receipt reconciliation (DB only)

`videoroll-c social-reconcile-tick` runs stale dispatch recovery and one receipt page. `social-reconcile-worker` runs immediately and every 15 seconds using the maintenance lifecycle (skip missed slots rather than burst, reconnect after five seconds on setup failure, no immediate replay of failed writes). Both require the full CMake build, normal configuration and exactly `VIDEOROLL_V2_ENABLE_SAU_PUBLISH=true`. The flag alone does not start this role. Do not run alongside the Rust social worker or another owner. This is **not** Rust `social-tick`: no dequeue, handoff, retry, SAU consumer, HTTP call, file access or supervisor change.

Dispatching intents strictly older than two minutes become unknown without finishing or releasing refs. For accepted/unknown intents the worker matches job UUID, task, platform and account and rechecks the pair under intent and job row locks. Submitted/published needs a nonblank ID or URL; nonblank originals are preserved. An unproven submitted Rust receipt with JSON boolean `receipt_verified: false` or an unknown job maps to unknown. Unknowns retain refs. Only a changed submitted/published/failed intent releases all `v2_sau_publish` refs for that intent UUID, atomically with the update. It never rewrites jobs or repairs refs on already-terminal intents.

The oldest 100 effective transitions are selected by update time then UUID; whitespace-only proof and string `"false"` do not consume slots as they can in the Rust prefilter. Busy pairs and changed identities are deferred. To avoid acting on unreadable Rust payloads, individual intents are held for out-of-range timestamps (UTC years outside 1–9999), missing required fields or unqualified metadata/options/response JSON (over 256 KiB rendered, nesting beyond 127 containers or numbers outside ±1e308). Holds or contention can fill a page; there is no whole-tick deadline. The dedicated session limits lock waits to 3 s and individual statements to 10 s. A receipt SQL error stops that page, not earlier commits. Test on disposable PG18 using the private-network command above with `tests/social_reconcile_isolated.py --c /path/to/full/videoroll-c --minimal /path/to/minimal/videoroll-c`.

### Authentication bucket GC

`videoroll-c auth-login-limit-gc` runs immediately and every five minutes; `auth-login-limit-gc-tick` runs one page and prints the affected count. It only deletes expired authentication rate-limit rows, keeping the original one-hour grace after block/window expiry, oldest-first order, 1,000-row limit and `SKIP LOCKED` for ongoing login attempts. It shares the worker maintenance process lifecycle but runs independently. It performs no upload or storage GC and does not change authentication configuration. Use the same private-network invocation as above with `tests/auth_login_limit_gc_isolated.py`; add `--full-cadence` to observe the five-minute interval.


`videoroll-c worker-reboot-recovery-tick` remains a separate explicit DB-only one-shot operation under the same exclusive ownership requirement; never a periodic tick. Remote renderer or nonblank gateway disables it. It reads the original host/boot identity files, selects only reversible native claims with matching persisted host/token and previous boot, and rechecks the lease under original task/workflow locks before refunding one attempt. It preserves operation heartbeat, original subtitle mirror behavior, and reboot-recovered event; no publication, claim, or external execution. Invalid/missing/overlong identity is a conservative no-op. A snapshot of more than 100,000 candidates fails before any recovery rather than silently truncating a startup batch; invalid environment bytes also conservatively disable recovery. Each candidate is committed separately as in Rust: a later error does not roll back prior successful refunds. There is no whole-operation deadline. File identity is not proof of a trusted mount or physical host; the original evidence semantics are retained. The legacy C ordinary download claim currently uses gethostname rather than /etc/hostname; this command deliberately retains the original Rust startup identity and does not broaden its matching. Guarded Rust/C differential: `tests/worker_reboot_recovery_differential.py`; its test-only PQntuples cardinality injection exercises the client hold branch, not the server or performance with 100001 physical rows.


`videoroll-c recover-failed-subtitle JOB_ID` is an explicit operator-only subset of the original Rust `recover-failed-media --job ID`: only failed subtitle jobs with the exact original two eligible errors. It keeps the original task/workflow/job locks, generation, attempt reset, subtitle mirror and atomic operator-recovery event, refuses publication evidence, newer generations and active sibling jobs, and checks only the latest raw asset for a nonempty regular file (no content, hash or size validation). The existing storage FD traversal rejects unsafe path components and symlinks below the configured root; a descriptor is held through commit. It may conservatively reject unreadable files and does not prove an atomic filesystem/DB fence. Original complete workflow configuration Value decode is guarded in SQL before eligibility; known invalid numbers/depth fail, near-f64 bounds and oversized configurations are held rather than mutated. Valid bounded opaque config stays untouched. No model, worker, render, publication, network request, or media file write is performed. Dubbing recovery remains unimplemented. The guarded actual Rust/C differential uses synthetic media and a disposable PostgreSQL instance: `tests/worker_failed_subtitle_recovery_differential.py`.

### Orchestrator SAU account recheck

The optional CMake switch `VR_WITH_SAU_CHECK_PROXY=ON` enables
`POST /api/v1/settings/publish/social/accounts/{id}/check` in the API.
Keep it off (default) unless ingress supplies canonical paths. A recheck
can enqueue work in the configured SAU service. Use a check-capable service
with the existing internal secret and social publisher URL. The native C
standalone service still relies on an external executor. Account deletion remains disabled.
The API sends only a canonical UUID and an empty POST via the bounded
social request pool. Run `tests/social_check_proxy_differential.py` with the
opt-in C binary and Rust reference against a disposable PostgreSQL instance
and mock SAU. This covers selected HTTP cases, not browser checks or raw
ingress normalization.

### Standalone SAU login cancellation

Set `VIDEOROLL_C_SAU_LOGIN_CANCEL=true` only on a local SAU listener
(loopback or Unix socket) with canonical request paths. Default off.
Authenticated `DELETE /login-sessions/{session_id}` shares the two-slot
SAU pool and locks the matching rust-sau-login row. Pending sessions finish
as canceled. Processing sessions retain the lease and signal canceling to
the existing worker. Terminal rows keep their original timestamps.
This switch starts no browser and does not enable account deletion.
Run `tests/sau_cancel_http.py` with the C binary and the Rust SAU executable
beside the configured Rust test binary. It uses synthetic rows and a
disposable socket-only database.

### C SAU recheck admission with the Rust executor

The standalone local SAU service accepts authenticated POST requests to
`/accounts/{account_id}/check` when `VIDEOROLL_C_SAU_EXTERNAL_CHECKER=true`.
Default off. Run one Rust checker on the same database before enabling it.
The C service locks the account, checks login and publishing conflicts and
reuses pending jobs. The checker owns browser execution and lease recovery.
The optional C orchestrator proxy is independent of this standalone route.
The systemd pair in deploy/sau uses loopback ports 18087 (C) and 18088
(Rust), the existing rust.env, and /opt/videoroll/runtime/sau-check with
both binaries, start.py, conf.py, and service-owned cookies and logs folders.
Test with tests/sau_check_http.py against disposable PG and a synthetic CLI.

### Orchestrator SAU account import

With canonical request paths at ingress, set `VIDEOROLL_C_SAU_IMPORT_PROXY=true`
on the C API to accept `POST /api/v1/settings/publish/social/accounts/{platform}`.
The switch defaults to off. The request needs a single Content-Length and
canonical multipart framing. The form is limited to 2 MiB and the JSON file
to 1 MiB. The C API trims the account name and forwards the original JSON
bytes once to the configured SAU owner over a trusted HTTPS or loopback HTTP
origin. The SAU owner handles persistence, rotation, and checking. Credentials
are held in memory and cleared from buffers owned by the C handler.

On the standalone listener, `VIDEOROLL_C_SAU_NATIVE_IMPORT=true` enables
`POST /accounts/{platform}` with the same framing and size limits. It defaults
to off and requires `VIDEOROLL_C_SAU_EXTERNAL_CHECKER=true`, canonical ingress,
and the Rust checker running on the same database. In one transaction the C
handler locks the account name and row, reuses the queued check when the
canonical bytes match, or supersedes the pending job and rotates credentials
before queuing a new check. C accepts finite decimal and exponent values,
including fractional cookie expiration times. C and Rust can round some of
those values differently during parsing, so switching owners can enqueue a
new check for an otherwise identical import. Use the existing Rust import path
when exact cross-owner deduplication is required. Account deletion remains
unavailable in the C listener.

### Standalone SAU publish admission

`VIDEOROLL_C_SAU_EXTERNAL_PUBLISHER=true` enables authenticated
`POST /sau/{platform}/publish` on a C SAU loopback or Unix listener with
canonical request paths. It defaults to off and requires the existing Rust
native SAU publisher on the same database. The C service admits jobs using the
shared task, account, batch, and receipt guards. It commits the publish job,
outbox row and inbox operation in one transaction. It starts no browser and
supports no legacy browser outbox. Request JSON is capped at 128 KiB and must
use a single Content-Length. Decimal numbers, duplicate JSON members, and
some historical receipt formats remain outside the C adapter's supported subset.

### Provider diagnostics

New backend builds enable Whisper, Groq and Cloudflare diagnostics at both authenticated HTTP entry points by default.
This requires libavformat, libavcodec and libavutil. Use
`VR_WITH_EMBEDDING_PROVIDER_TESTS=ON` for remote and local OpenVINO embedding tests.
Embedding diagnostics default off. Set `VR_WITH_ASR_PROVIDER_TESTS=OFF` for ASR preflight only. Existing endpoint and credential destination
checks still apply. With the options disabled, the routes only run preflight checks.
Local OpenVINO runs the configured inference engine with models under
`SUBTITLE_RAG_EMBEDDING_MODEL_DIR` and verifies the required model files.

On Linux, enable both options and build the separate `asr-offline` target.
Set `VIDEOROLL_C_TEST_BINARY` to that binary and run
`tests/asr_mock_http.py` with the usual Rust test binary setting.
The target replaces both provider POST functions at link time. No provider
traffic or real account is required. Never install this test binary.

### Translation connectivity test

Build with `VR_WITH_TRANSLATE_PROVIDER_TESTS=ON` for the authenticated
`POST /api/v1/subtitle/translate/test` and standalone
`POST /subtitle/translate/test` endpoints. The default remains validation
only. The optional execution path supports the OpenAI-compatible and
Index-Translate adapters over the existing public HTTPS transport. It
does not enable local HTTP endpoints. Each settings document is capped at
4 MiB. Model I/O runs outside the shared settings lock. Usage is recorded
once per completed transport attempt, before parsing the translated text.

For offline testing, enable all three provider test build options and use
the Linux `asr-offline` target with `tests/translate_mock_http.py`. The
fixture checks both HTTP roles, model selection, fallback, error handling
and usage totals against isolated PostgreSQL. It never contacts a provider.

### V1 knowledge writes

Build with `VR_WITH_KNOWLEDGE_WRITES=ON` and set
`VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=1` or `true` to allow
authenticated POST requests to `knowledge/items`, `knowledge/import`,
`knowledge/rebuild-embeddings` and `dictionaries/promote` under
`/api/v1/subtitle/` or the standalone `/subtitle/` prefix.
The build option defaults off. The remote path uses the stored
`subtitle.translate` OpenAI-compatible settings and the existing
`SUBTITLE_RAG_EMBEDDING_API_KEY` fallback. The local path uses the OpenVINO
engine and trusted model root described above. C takes a shared model
directory lock during inference to coordinate with C model writers. Rust
model writers do not share that lock. C starts an engine process for each
inference and reclaims it within a bounded period.

The worker has a 210 second admission and network budget including retries.
Each provider attempt uses the remaining network budget, reserving five
seconds for persistence. Commit/rollback and connection recovery can finish
after that budget; an unconfirmed rollback discards its pool connection.
Imports commit per successful item. When a batch fails after a confirmed
commit, the error includes `committed_rows` and `write_outcome_unknown`.
The count includes multiple updates to the same item. Check already imported
rows before retrying an interrupted batch, especially documents. Rebuilds
commit once and use a savepoint per update. A failed remote embedding
preserves any previous vector on a term update. Documents require a
successful embedding.

Enable the ASR and embedding test options above for the Linux `asr-offline`
target. With that target as `VIDEOROLL_C_TEST_BINARY` and a matching
`VIDEOROLL_RUST_TEST_BINARY`, run `tests/knowledge_mock_http.py`. It uses
an isolated pgvector database, compares keyless responses to Rust and tests
remote writes with the link-time mock.

### Dashboard, queue and local render controls

The C orchestrator serves authenticated V1 system overview (three-second
cache), global queue pause, local render device profile reads and updates,
and terminal cleanup progress. Render updates use the Rust control flags
and expected_version. Queue pause shares the scheduler job-claim lock.
Both cleanup POST routes return 409 when disabled. Terminal cleanup
remains on Rust. The workdir cleanup POST is available when its existing
write flag is enabled.

Run `tests/control_http.py` with the C and Rust test binaries against the
isolated PostgreSQL fixture. It compares status, JSON, profile conflicts,
pause versions, lease visibility and cache refresh. Sample timestamps are
checked for advancement independently on each server.


### Workdir cleanup

The C workdir cleanup uses the same settings lease, active-task checks,
recent-file grace period and 50-directory batch limit as Rust. It rescans
each eligible directory immediately before removal. It holds directory
descriptors and refuses to cross mounted filesystems. A directory is moved
to a private .videoroll-cleanup folder under the workdir before removal.
Failed removals are restored when possible. Inspect that folder if a result
reports that restoration failed. Each staged directory contains an origin
file with its original relative path. A later cleanup restores staged
directories without overwriting existing paths, then rechecks task status.
A failed recursive removal can have already removed some files, which is
noted in the response. The active lease is renewed during recursive removal.

The tests/workdir_cleanup_http.py fixture compares the C and Rust APIs
against an isolated database and temporary trees. The Linux-only
workdir-cleanup-offline target injects one unlink failure for recovery
testing. Do not install that test binary.

### Terminal storage cleanup migration

The authenticated `POST /api/v1/maintenance/storage/cleanup-terminal` runs only
with `VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP`. It keeps the shared Rust lease,
checks task ownership, live work, references and retention holds, and stages
regular files under the initially opened storage directory. It removes staged
files after commit. Recovery inspects interrupted stages before a fresh
eligibility check and preserves replacement paths. Staging requires
same-filesystem rename and directory fsync. An uncertain shared-file commit
can leave a restored orphan that requires reconciliation.

The manual YouDub phase runs after shared cleanup when
`VIDEOROLL_V2_YOUDUB_RUNTIME`, `VIDEOROLL_V2_YOUDUB_PYTHON` and
`VIDEOROLL_V2_YOUDUB_BRIDGE` are configured. C checks the original UUIDv5,
active work, manual holds and publication rules under the task lock, then runs
the original bridge with a 90-second timeout and 1 MiB stdout limit. It
renews the cleanup lease while the bridge runs. It holds the settings row
through receipt commit and counts only confirmed `storage.youdub_cache_cleaned`
receipts. Progress reports shared and YouDub bytes separately, and the final
response totals them. The bridge preserves the SQLite ledger. If the bridge
removes files before a failed receipt commit, a retry can write a receipt with
zero directories and bytes. The previous deletion's counts cannot be recovered.
This change enables no scheduled cleanup. The route stays `partial` pending
isolated PostgreSQL and HTTP regression testing.

Build `vr_terminal_youdub_run_core_test` and `vr_terminal_youdub_bridge_core_test`
and run `backend/c/tests/terminal_youdub_run_test.py` and
`backend/c/tests/terminal_youdub_bridge_test.py` with `VIDEOROLL_C_TEST_BINARY`
pointing to the build's `videoroll-c`. The runner test uses the actual bridge,
a temporary SQLite ledger and a simulated database boundary. The supervisor
test covers timeout, cancellation, lease loss and child process cleanup.

`backend/c/tests/terminal_cleanup_http_test.py` creates its own PostgreSQL
container and temporary storage. It compares the Rust and C responses, files
and YouDub receipts and tests retry after a deferred receipt failure. Set
`VIDEOROLL_C_TEST_BINARY` and `VIDEOROLL_RUST_TEST_BINARY` to matching test
binaries. `terminal_youdub_proof_test.py` covers eligibility decisions.
`terminal_cleanup_run_test.py` compares shared storage counters and database
state. `terminal_pending_record_test.py` exercises permission-denied removal
with a test-only UID change. `terminal_cleanup_crash_http_test.py` covers
process termination and path collision using disposable PostgreSQL.
`terminal_cleanup_pin_test.py` and `terminal_cleanup_stage_test.py` cover filesystem
root replacement and journal recovery offline.

### Subtitle model management

Authenticated V1 and subtitle-service routes can download and delete Whisper
and embedding models. Download workers use the saved proxy and Hugging Face
token and prefer the manifest commit SHA for file requests. They stage files
before installation and use an atomic directory exchange for forced replacement.
The embedding download request can use the configured model directory.

Whisper upload accepts the first file with a ZIP suffix. It requires a single
Content-Length header and accepts at most 20 GiB of compressed data and 40 GiB
of extracted data, with limits of 100,000 entries and 64 MiB for the central
directory. The upload validates before installing into the configured model
directory. Cancellation before installation discards the unpublished data.

The authenticated V1 and subtitle-service model proxy check sends a bounded GET
for Hugging Face connectivity. It uses an explicit or saved ASR proxy. The
check disables environment proxies and redirects. Connections made by this
process use public IP addresses. Target URLs use the default HTTP or HTTPS
port. The reply omits proxy credentials and limits returned error detail.

Dictionary uploads (`POST /subtitle/dictionaries/import`, API and
subtitle-service HMAC) retain the existing write gate and now route declared
multipart requests above 2 MiB to a worker-side bounded streaming receiver.
The listener rejects ambiguous/duplicate Content-Length and chunked framing,
accepts at most 513 MiB of declared body (512 MiB file), and holds one import
reservation through receive, archive, transaction and cleanup. It queues at
most 1 MiB of receive data, pauses/resumes ingress using high/low water marks,
and never runs filesystem writes or SQL on the HTTP callback. Complete valid
archives stay durable even when the later configuration/parser/transaction fails;
malformed or interrupted multipart receive aborts its unpublished archive.
The existing per-record/field/XML limits (64 MiB XML), 15 minute receive
admission, 30 second core persistence guard and 40 second response wait remain
intentional bounded divergence from Rust; they do not guarantee a complete
512 MiB import. Raw URI/framing and large live listener behavior still require
qualification. The isolated `dictionary_import_http_differential.py` now includes
large positive/negative gateway and HMAC cases, disconnect/re-admission, and
header-only oversize checks. Source only: no runtime exercise in this migration
commit.

### SAU login start admission

Both protected POST paths now perform bounded typed JSON extraction using
existing API or standalone HMAC auth, with the original gateway's
`deny_unknown_fields`, native `Start` ignored fields, positional struct
input and backend-specific validation order. The C standalone role returns
the original 409 after extraction unless `VIDEOROLL_C_SAU_EXTERNAL_LOGIN=true`
is set. This switch requires a loopback or Unix socket listener with canonical
request paths at ingress. Configure the existing Rust login and checker workers
on the same PostgreSQL database and set the same `SOCIAL_LOGIN_BROWSER_URL` in
both processes if overriding the default. The C listener bounds that URL to
4096 bytes, takes the global session and account locks, captures the account
snapshot and enqueues one `rust-sau-login` operation in one transaction. A
successful response confirms admission. Browser execution and recovery stay
with Rust.

The orchestrator can opt into `VR_WITH_SAU_LOGIN_PROXY=ON` plus
`VIDEOROLL_C_SAU_LOGIN_PROXY=true` only with canonical HTTP ingress and an
operator-qualified separate working Rust SAU login owner. The configured
`VIDEOROLL_V2_SOCIAL_PUBLISHER_URL` must be a literal
`http://127.0.0.1:<port>` origin. Only exact platform enums and the validated
name reach a single bounded HMAC POST with a pinned local socket; no
proxy, redirect, retry, query or external network is used. A successful
upstream reply must be exact HTTP 200 and contain the original eight-field
starting-session receipt matching the requested platform/name, UUID, safe
browser path and bounded Chrono UTC timestamp (calendar validation via the
shared RFC3339 parser and AutoSi precision). Any other success-class status
or malformed receipt is uncertain 502, with no replay. The receipt is
forwarded as admission, not proof of a completed browser login. Nonlocal
origins, raw URI normalization without canonical ingress, dynamic typed
error text, native C browser execution/lease recovery and actual worker
completion remain unqualified. The opt-in is OFF by default.

`tests/sau_login_proxy_http.py` is a source-only isolated Rust/C gateway
and native-disabled differential with the existing owned Rust SAU intake
router fixture (no browser worker). It compares real pending DB admission,
full operation-inbox receipt, global busy conflict, MIME/auth/type/name
rejections and native disabled gate. Separate synthetic local malformed
HTTP acknowledgements must fail closed at 502 with one POST per request
and unchanged ledger, not fake a durable positive result. The future
fixture uses exact owned B83/B88 private PG, role argv/PID/net/mnt,
bounded reads and traced PG/explicit local sidecar connections, retains
resources if cleanup is uncertain, and requires --parent-netns plus
--rust-api-sha256, --c-sha256, --rust-sidecar-sha256. No fixture or production
runtime was run in this source-only correction.
