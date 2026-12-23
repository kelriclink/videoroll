# Rust/C read precision regression (2026-12-23)

Baseline Rust: existing a829cd4 binary, unchanged Rust source at 9427237.

Reviewed Rust `legacy_contracts.rs::{converted,subtitle_jobs,publish_jobs,read_visible_task,LimitQuery}`,
`publish.rs::has_confirmed_result`, `youtube_meta.rs::{cached,progress}` and `error.rs::AppError`;
the original operation_inbox-backed vr2_jobs view in migration 20261123000023;
frontend tasks API calls for subtitle_jobs, publish_jobs and youtube_download_progress.
Compared C registry, server dispatch and task_read.c SQL, youtube_meta.c progress and cached metadata,
existing youtube_download_progress.py and youtube_metadata.py.

Three registry handlers were unreachable because server.c compared different names. C now
dispatches the exact catalog names. Successful native download ETA is 0, not null;
cached metadata absent returns Rust's specific 404 detail without global error changes.

`read_precision_differential.py` creates an isolated PG18 container with original full migrations,
runs actual Rust and C APIs on random localhost ports, seeds one historical task and runs the 29
read scenarios (including missing task, missing metadata, invalid UUID) plus six nonempty limit
comparisons of converted/publish/subtitle rows. Results: 27 exact, 7 date-format-only
differences (datetime normalization for known date fields preserves actual instant), 1 known
invalid-UUID body/media-type mismatch. Missing task 404 and unauthenticated 401 status checks
pass for affected routes. Nested values' Python types are compared separately. The old
download progress and metadata GET/POST regression scripts also pass on isolated random ports
with offline yt-dlp. Debug build, assertion-enabled download-progress unit and route audit pass.

No schema, frontend, Rust, production, or registry status changes. This sample does not verify
all populated cases, exact error envelopes, authentication variants or persistent DB effects;
no contract_verified claim. Invalid UUID error media type/details and exact UTC formatting
remain different. Mixed/real-platform publish histories require their own differential suite.

## Localized not-found envelopes

Reviewed `youtube_meta.rs::{read_metadata,latest_info,progress,historical_progress}`,
`legacy_contracts.rs::read_visible_task`, `render_management_read_v1.rs::{execution,executions,execution_payload}`,
`error.rs::AppError::into_response`, API authorization and route dispatch, read-only frontend
`tasks.ts` and `renderManagement.ts`, C `vr_task_youtube_metadata`,
`vr_task_youtube_download_progress`, and render management detail dispatch.
The two missing-task YouTube GETs and missing render execution GET now return the
Rust 404 envelope, including "resource not found:" prefix. Render write actions and shared
HTTP error handling remain unchanged.

The extended read differential passed 38 compared cases: 30 exact, 7 timestamps equivalent,
1 known invalid UUID format difference. Additional three missing-resource auth statuses and
three invalid UUID checks confirmed 401 and 400 respectively; invalid UUID body/media type
still differs. All 3 prior affected workflows retained their positive read behavior:
original youtube_download_progress.py, youtube_metadata.py, and Rust's
render_management_read_v1_isolated.py ran against C in an isolated PG18 and a random API port.
Debug build, assertion-enabled download progress unit and route audit passed. No full contract
verification claim.

## Typed task and asset UTC serialization

Reviewed Rust `legacy_contracts.rs::{V1Task,list_tasks,get_task,read_visible_task,
task_assets,converted,stop_task,resume_task,create_task}`, `domain.rs::AssetInfo`
(DateTime<Utc> serde), publish legacy reconciliation, frontend task and asset API
DTOs, and C consumers of task_view and vr_task_get_visible_json including
task_create and stop/resume. Rust's typed DTOs serialize UTC with Z and Chrono's
AutoSi fractional precision; PostgreSQL JSON serializers strip trailing zeros
and use +00:00. SQL-built opaque Value objects (e.g. subtitle, historical publish,
playout) intentionally differ and are not normalized globally.

For V1Task and AssetInfo projections only, serialize normal finite UTC
timestamps with second, millisecond or microsecond precision; preserve raw
timestamp columns for sort/filter and all DB state. Includes task list refresh
following receipt reconciliation, single task readback in mutations, raw assets
and nested converted task/final/cover DTOs. No schema changes.

Extended Rust/C sample passed 43 comparisons (39 exact, up to 3 equivalent
timestamp representations on unrelated DTOs, 1 known UUID format). Explicit
whole-second, millisecond with trailing zero, microsecond with trailing zero,
+08/-05 offsets and within-second chronological ordering verified, including
actual repaired task list and post-reconcile persistent PUBLISHED state.
Create and task control regression scripts also passed. The full
task_publish_reconcile.py suite needs psycopg, absent on Link; the changed
refresh path is tested in the differential directly without installing new
dependencies. Unusual dates outside four-digit years/infinity were not verified.
Native publish/dubbing typed timestamps remain separate scope.

## Native job timestamp projections

Reviewed Rust `legacy_contracts.rs::{publish_jobs,dubbing_jobs,subtitle_jobs,LimitQuery,
read_visible_task}`, `publish.rs::has_confirmed_result`, operation_inbox and SAU intent views
(migrations 20261123000023 and 20261123000028), C task_read queries and frontend
tasks.ts job DTO calls. Native publish jobs, native dubbing jobs and SAU intents convert
typed DateTime<Utc> values through serde (including nullable start/finish times); mixed
publish jobs, recovered historical publish/dubbing rows, and both subtitle branches
return PostgreSQL jsonb Values, including their original +00:00 and trimmed fractions.
Only the typed branches now format exact Chrono UTC strings. Ordering still uses raw
timestamp columns, and nested arbitrary JSON such as request.created_at is untouched.

The expanded dual-runtime fixture passed 47 compared scenarios (46 exact, one
known invalid UUID discrepancy on this run; the unrelated download progress
timestamp can vary by fraction). Populated native publish jobs ordered across an exact
second, nullable starts, SAU intent, mixed/historical publish, native/historical dubbing
and native/legacy subtitle rows all compared exactly, including explicit time offset,
microsecond and millisecond values. Old historical_p2_render.py isolated real FFmpeg
admission/settlement/corruption regression passed. Debug build, assertion-enabled unit
and inventory audit passed. Download-progress native Rust uses .to_rfc3339(), which
retains +00:00 (unlike serde Z), and was deliberately left for separate coordination
with the download worker. No global formatting change, no contract_verified claim.

## Download progress timestamp projection

Reviewed Rust `youtube_meta.rs::{progress,historical_progress}`,
`download_runtime.rs::active_progress`, operation_inbox-backed vr2_jobs and
progress view, C `vr_task_youtube_download_progress` and its authenticated
HTTP dispatch, frontend `tasks.ts::YouTubeDownloadProgress`, original
youtube_download_progress.py. Native job updated_at and expired/queued/pending
historic-operation overrides are typed `.to_rfc3339()` (not serde Z), so emit
UTC +00:00 and AutoSi 0/3/6 fractions. Historic stored arbitrary JSON updated_at
is not transformed when the Rust historical branch preserves it. No task,
progress, lease, scheduler or storage writes; SQL query split to keep C17
translation limits and avoid compiler warning.

Isolated dual-runtime sample: 57 compared cases, 56 exactly matched and one
known invalid UUID body/media-type discrepancy. New native pending/failed/
succeeded and legacy no-operation/queued/pending/expired/active/failed/completed
states tested with seconds, millisecond and microsecond trailing zeros, +08/-05
input offsets and preserved opaque JSON; the stored JSON was read back unchanged.
Original progress regression on separate random-port disposable PG18 passed.
Debug build, assertions and route audit passed.

Invalid UUID status 400 matches but Rust Axum's Path extractor accepts additional
UUID lexical forms and emits parser-specific plain text, whereas C's
task_uuid_from_path validates fixed canonical segments and uses shared JSON
response. Reproducing only one message would leave inconsistent behavior;
no global parser, URL routing or error-content-type change in this batch.

## Localized task GET UUID extraction

Reviewed Rust legacy_contracts.rs::get_task, youtube_meta.rs::read_metadata/progress
and their Path<Uuid> registration, the original uuid 1.29.3 parser/error diagnostics
and Axum 0.8.9 Path rejection implementation, api.rs::authorize, frontend tasks API
and C canonical task path parser, route dispatch and existing retirement diagnostic
handler. Scoped read-only detail, metadata and download-progress routes now
accept canonical, simple, braced and URN values, normalize to canonical UUID for
DB access, and send Axum-style 400 text/plain; charset=utf-8 error bytes. The
authorization gate still precedes extraction. No write, worker, render or retired
route behavior changed, and no global HTTP or route rewrite.

Actual isolated Rust/C differential: 114 exact comparisons, including 3×5 valid
UUID spelling requests, 3×14 invalid raw UUID requests (full status/header/body
bytes, malformed group/length/character, UTF8, percent encoding, wrapped short and
overlong), and 3 unauthorized malformed requests checked separately. Other
read scenarios and timestamps pass; malformed render UUID remains documented
separately. Original metadata GET/POST and progress regression scripts passed
in another disposable random-port PG18. Debug build, unit and 217-route audit pass.
These samples do not claim all possible HTTP path-normalization cases (e.g.
encoded slash/NUL or malformed percent encodings), or parity outside the three
routes. No full contract status change.

## Localized render execution GET UUID extraction

Reviewed original Rust render_management_read_v1.rs::execution, router Path<Uuid>
registration, EXEC_SQL/runtime predicates, execution_payload and worker/job/task
joins; api.rs legacy authorization middleware, AppError::NotFound response,
uuid 1.29.3 and Axum 0.8.9 Path key diagnostics, original isolated render read
test and frontend renderManagement.ts callers. C execution detail SQL and
dispatch were compared, including native/historical flags and separate write
action UUID parser. The shared *read-only* UUID segment parser now accepts the
render execution key, preserving the exact task GET behavior and existing
mutating render routes. The error names `execution_id`, not task `id`; valid
simple, braced and URN forms bind the canonical normalized UUID.

Actual dual-runtime disposable PG18 with random HTTP ports: 138 comparisons,
133 exact and 5 existing populated render execution DTO timestamp serialization
differences (the same instant, Rust Z vs C offset). For those five, the complete
within-runtime payload is identical for each UUID spelling, and paired payloads
match after typed timestamp normalization. Five missing-ID spellings match 404
exactly; 14 malformed raw render URLs match 400 status, Content-Type and body
bytes (group, length, invalid character, Unicode, escaped spelling, wrappers).
Three valid/malformed unauthenticated requests return identical 401 and are
checked separately. Previously tested task GET paths remain exact. No writes,
authorization changes, query extraction changes, runtime flags or DTO
timestamp rewriting. Original render read regression adapted to another
random-port disposable PG18. Full Debug build and contract audit pass.

## Typed render-management UTC serialization

Compared full original Rust render_management_read_v1.rs worker_payload,
enrollments, execution_payload, WORKER_SQL/EXEC_SQL and read endpoints; also
render_management_control_v1.rs shared worker/execution projections and
enrollment_json/create typed expiry. Compared their C equivalents, native
heartbeat derivation, timestamp SQL ordering/filtering, original isolated
render read/admin tests and frontend render management API/consumers.
PostgreSQL timestamptz projections now serialize like Chrono serde UTC:
second-only or exactly three/six fractional digits with Z and SQL NULL
preserved. Limited to management response fields (worker last_seen_at,
enrollment expires_at/consumed_at/created_at, execution lease_until,
heartbeat_at/started_at/finished_at), including shared mutation response
projections and create/revoke enrollment. No SQL write predicates,
authorization, routes, native heartbeat logic or worker protocol payloads
changed. Raw timestamp ORDER BY and filter columns untouched; nested
resources/labels/render_spec/metrics preserve original opaque JSON strings.

Actual dual runtime disposable PG18/random HTTP ports: 149 paired comparisons,
all exact. Added populated legacy worker/enrollment/execution lists and detail
including 0/3/6 digits, offset +08/-05, trailing zeros, NULL and non-NULL values,
opaque JSON and order/limit boundaries. Prior 5 valid render UUID detail
comparisons now exactly match. Restarted only isolated API instances with native
management enabled, seeded a real awaiting native render job/workflow, verified
native worker and enrollment lists, native and mixed execution list/detail,
derived updated_at heartbeat, lease and null finish. Exact repeated worker
PATCH and enrollment revoke; both runtimes' newly created invitation expiration
matched their own projected database row (random IDs/token/time not compared).
All previously exact malformed UUID and auth checks pass. Debug C17 build and
original Rust isolated render management read regression on C pass. Ordinary
finite four-digit dates tested; exotic years/infinity, unrelated worker wire
protocol and all possible management mutations remain outside these samples.

## Localized task stop/resume mutation UUID extraction

Before changes, real paired isolated PG18 sampling on 38d5780 showed both
POST /tasks/{id}/actions/{stop,resume} returned C JSON 400 for malformed UUID
instead of Rust's Axum plain-text rejection, and valid simple/braced/URN missing
IDs returned C 400 instead of Rust 404. Canonical missing, disallowed current
state and unauthorized statuses/body were already exact.

Reviewed original legacy_contracts.rs::stop_task/resume_task, router Path<Uuid>
(with no Json body extractor), read_visible_task/V1Task, api.rs::authorize,
AppError, scheduler.rs::stop_task_compat/resume_task_compat and lock_control_task,
lock_control_ledgers, stop_task_locked/resume_task_locked, task_control_fence,
legacy_control_fence, control_flow, historical cancellation intent and
stop_remote_render, ownership blockers and the C task_control transaction/
read DTO. Compared frontend tasks.ts/TasksPage.tsx and original task control
tests. Reuse the already exact UUID decoder only for these two routes, after
the same authorization gate. No changed stop/resume state, transaction,
lock/fence, body, bulk or other mutation/worker behavior.

Dedicated task_control_path_differential.py runs real Rust and C on randomly
bound HTTP and disposable complete PostgreSQL18. Passed 54 exact raw status,
Content-Type and bytes comparisons: 2 actions × (5 missing UUID spellings,
5 disallowed-published spellings, 14 malformed, 3 unauthorized). Asserted
protected rows including timestamp unchanged. Five paired historical sequences
stop, idempotent stop and resume across canonical/uppercase/simple/braced/URN,
including deliberately malformed JSON that both implementations ignore.
Successful DTOs match apart from per-fixture identity and actual mutation clock;
updated_at is checked against stored DB time, idempotent stop preserves it.
Native simple UUID stop and URN resume retained current Stage Job ID/state,
paused/resumed the exact workflow and emitted exactly the two expected events.
No broad parser or URL normalization changes. Encoded slash/NUL, invalid
percent encodings, every business fence and worker scheduling are not claimed
by this targeted test.

## Task asset/subtitle/dubbing/publish job list Path UUID extraction

Actual Rust/C pre-edit sample on 38d5780 + task-control precision verified
all four GET routes returned C JSON 400 instead of Axum text for malformed
UUID, and C 400 for valid simple, braced and URN spellings instead of 200.
Canonical 200/404 already matched. For the job lists, malformed path combined
with invalid limit showed that Rust's Path extractor takes precedence.

Reviewed original legacy_contracts.rs::task_assets/subtitle_jobs/dubbing_jobs/
publish_jobs, Path(id) and optional Query<LimitQuery> registration, visible task
guard, typed AssetInfo and Rust/native/legacy/mixed/SAU job projections (including
dubbing P2 progress/receipt joins and separate sidecar limits). Compared C
server handlers/query_limit and task_read.c corresponding access/existence,
limits/SQL/payloads, original frontend tasks API and existing populated
read precision fixture. Only replace their individual path decoders with the
same reviewed Axum-style single-ID decoder. No query parsing/limits, auth,
DB SQL/ordering, other routes, mutation or worker behavior changed.

Full paired isolated PG18/random ports: 250 comparisons, all exact. Added 101
comparisons across these four routes: 5 populated UUID spellings each, 4 missing
spellings each, 14 malformed raw status/Content-Type/body each, three malformed
path+query precedence checks, and 6 valid limit checks. Separately checked
12 unauthorized requests. Includes real assets and native/legacy/mixed job
fixtures; no empty-list-only assertion. Existing native/legacy render,
task, timestamp and prior raw UUID regressions continue passing. Full Debug
build, unit and route audit pass. Malformed query *alone* and broad URL
normalization cases remain outside this localized patch.

## Task playout/batch/meta/review GET path and typed batch receipts

Before edits, real paired isolated sampling found these four GET routes
returned C JSON 400 on malformed UUID, and rejected valid simple/braced/URN
IDs instead of reaching Rust's existing visibility and lookup. Batch Path
parameter is named `task_id`, unlike the other three `id` routes. A separate
populated batch sample confirmed typed Chrono dates were C raw PG offset
strings, and integer out-of-range limit 0/101 missed Rust's invalid input
prefix. GET draft also has UUID discrepancy, but can invoke title AI and
record usage for unsaved YouTube metadata; left separate rather than
silently broadening this patch.

Reviewed original legacy_contracts.rs::playout_assets (ready links/opaque PG
JSON), legacy_reliability_v1.rs::publish_batches, BatchQuery/receipt/job_error/
merge_outcomes, publish_meta.rs::read_saved/saved and canonical storage
fallback, publish_review.rs::read_review/settings/subtitle_content/fingerprint
and read-only saved-result logic, their route keys, shared visibility, auth
and AppError. Compared C per-route handlers, task_read.c projection,
publish_review.c fingerprint/storage logic, frontend tasks API and existing
metadata/review/playout tests. Only these GET paths accept original UUID
forms; batch key diagnostic exact; valid parsed integer range failures add
prefix. Serialize only batch receipt's four typed date fields (not nested
outcomes, raw SQL sorting or playout's intentional opaque PG JSON). Split
static SQL strings to avoid C17 length warning. No global query or routing
rewrite, writes, draft/AI, mutation or worker behavior changed.

Full real disposable PG18/random-port Rust/C sample: 357/357 comparisons
exact, 107 added. Four routes seven valid ID/ownership cases each (historical
and native task), four missing spellings each, 56 raw malformed UUID cases,
one bad Path+Query precedence, four batch range/limit tests and two changed
review/corrupt metadata tests. Separately 12 unauthorized 401. Populated ready
and excluded staging links, actual two batch receipts with merged job error,
UTC 0/3/6 fraction/null and raw outcomes, original metadata file and DB
fallback plus current vs stale review fingerprint. Asserted task/link/batch
rows and read metadata file unchanged. Original file corruption rejected exactly.
Debug build without new warning, unit and route audit passed.

Known pre-edit global path discrepancy reproduced independently: URL
`/tasks/bad%3Fabc/publish_batches` reaches Rust Path value `bad?abc` and key
`task_id`; C truncates already decoded `?` and responds as task detail
with Path key `id` and value `bad`. Likewise other suffixes. Not corrected
here, no global URL parser alteration; malformed Query alone, encoded
slash/NUL/question-mark, invalid percent encodings remain unclaimed.

Original C publish_meta.py, publish_review_read.py and task_playout.py regression scripts also passed on another random-port disposable PG18, with a disposable playout root.

## Decoded question-mark routing safety — residual raw-path blocker

Actual pre-edit Rust/C requests on disposable PG18 showed that
`POST /api/v1/tasks/<fixture>/actions/stop%3Fjunk` returned Rust 404 without
changing the row, but C returned 200 and canceled the fixture. Likewise
`PATCH /api/v1/youtube/sources/<fixture>%3Fjunk` returned Rust 400 unchanged
but C 200 and changed enabled to false. Both genuine `?ignored=1` query
requests intentionally succeeded. A malformed encoded question mark in a
task path parameter before a suffix could route to task detail rather than
the selected list route. Static settings routes were also reachable with
decoded question-mark suffixes.

Reviewed original Rust api.rs middleware/router, Axum 0.8.9 route parameter
decoding after matching, legacy task control and source Path handlers/
transactional state changes, native/legacy worker protocol, auth/status,
SAU GET/DELETE and upstream fixed path/authorization; compared C server
dispatch, route matching, upload pre-dispatch, YouTube source UUID parser
and SAU prior local exception. Official libwebsockets v4.3.5 HTTP parser,
[parsers.c lines 772–928](https://github.com/warmcat/libwebsockets/blob/v4.3.5/lib/roles/http/parsers.c#L772-L928),
percent-decodes before path processing; only a literal (unencoded) question
mark switches to the URI argument token. The installed library's public
headers/documentation expose an already parsed URI, query fragment API and
reject encoded NUL in paths. An actual temporary LD_PRELOAD probe of the
installed binary proved literal `?probe=1&limit=2` yields path bytes
`/api/v1/settings/review` with two WSI_TOKEN_HTTP_URI_ARGS fragments;
`%3Fprobe=1` instead yields decoded path bytes including the question mark,
with no URI args. Therefore remove redundant path truncation rather than
reimplement HTTP parsing. Add a defensive explicit-length embedded-NUL
rejection before C-string routing. Remove the second question-mark
delimiter in the source UUID helper; existing SAU exception is no longer
necessary, and its decoded UUID validation remains unchanged. No auth,
SQL/lease, callback lifecycle, or actual query extraction edits.

New http_decoded_path_differential.py uses real Rust/C with random loopback
ports and disposable PG18, plus a deterministic loopback-only HMAC-verified
SAU fake. Verified canonical and true-query static settings/task list/health/
ready/auth/status and both worker protocol paths; exact task/batch UUID
decoded question mark and hash raw diagnostics, authorization precedence,
list numeric limits and NUL transport rejection. Confirmed malformed paths
including encoded question mark, hash, NUL and double escaped question mark
cannot mutate single/bulk task stop or source PATCH/DELETE; protected rows'
timestamps unchanged. Valid true query task stop/resume and source patch
still work. Fake SAU GET and DELETE deliver exactly the same fixed path,
method and credential to local fake with and without true queries;
malformed path emits no wire request. Generic static route rejection
envelopes and source UUID rejection format may differ; both reject safely.

**Production cutover remains blocked by raw encoded separator/dot
normalization.** Installed libwebsockets 4.3.5 transforms literal,
percent-encoded slash, repeated slash and dot segments before this callback.
The official parser source above performs that normalization unconditionally
in the path state machine. The public
[context/vhost header](https://github.com/warmcat/libwebsockets/blob/v4.3.5/include/libwebsockets/lws-context-vhost.h)
has no normalization toggle found; the documented FILTER_HTTP_CONNECTION
callback already receives the parsed request. Temporary probe gave
byte-identical path and zero query arguments for
`/settings/review`, `/settings%2Freview`, `/settings/./review` and
`/settings/unused/../review`. The original raw target is irrecoverable
from those public parsed tokens. Proven unsafe fixture requests
`POST /tasks/<id>%2Factions%2Fstop`, `/actions%2Fstop`,
`/actions/stop/../stop` (and `/actions/./stop`) normalize into valid C
mutations whereas Rust rejects them. This commit does not claim to fix
those or broadly rewrite URL handling. The optional
`http_decoded_path_differential.py --require-raw-path-fidelity` is a separate
production acceptance gate requiring each malformed raw target to reject
without a state change; currently fails. Do not bypass this gate or switch
production: choose an HTTP library-supported raw-path policy or vetted
ingress that validates the raw target before normalization, prevents direct
backend bypass, and test all ingress/worker/direct callers (including HTTP/2,
queries, uploads and streaming). No insecure decoded-string workaround
can distinguish identical parser outputs.

## Raw ingress experiment (not a production configuration)

A separate proof-of-concept, caddy_raw_path_ingress_experiment.py, uses the
official Caddy 2.11.2 Debian trixie-backports package extracted into a
unique disposable directory, verified against APT package metadata SHA256
e11c13b0e0e62ec7b28a04add94b9af276c27fa8e7ee6c0da6165fb7cb8c3989.
No package install, service enable, existing Caddy process/config or public
port is involved. The experiment requires an independently verified Caddy
binary supplied through VIDEOROLL_CADDY_TEST_BINARY plus existing development
dependencies; it does not download/install a binary itself.

Official [Caddy v2.11.2 replacer](https://github.com/caddyserver/caddy/blob/v2.11.2/modules/caddyhttp/replacer.go#L234-L260)
exposes original RequestURI, whereas the original path placeholder uses the
already decoded URL.Path. Use original URI rather than decoded path or a
rewrite capture. The official [CEL matcher documentation](https://caddyserver.com/docs/caddyfile/matchers#expression)
supports regex/boolean conditions; [binding](https://caddyserver.com/docs/caddyfile/directives/bind)
supports Unix listeners and [H2C](https://caddyserver.com/docs/json/apps/http/servers/protocols/)
supports HTTP/2 on cleartext private listeners. Validate before proxy
routing, retain true query data, avoid URI rewrites and never trust a
client-supplied raw-target header as admission.

Proof uses a deliberately conservative raw path allowlist: ordinary ASCII
path segments, or percent escapes only within a complete legal UUID lexical
segment (including braced, simple, URN, case and encoded ASCII UUID bytes).
A separate dot-only segment exclusion; no embedded slash/backslash,
non-UUID percent escape, repeated slash or control-byte path. Static route
letters cannot be decoded into another route, e.g. encoded `%73top`. True
query suffix unrestricted by the path policy, so query values containing
encoded slash are not spuriously rejected. Corroborated Caddy's
raw RequestURI and HTTP/1.1 / HTTP/2 h2c with an actual temporary probe before
running the real API experiment.

Actual C backend + Caddy in a distinct disposable Linux network namespace
(loopback brought up only inside it). C backend listens only on that
namespace's loopback TCP. Host connection to same backend port refused;
network namespace identity differs. Caddy's sole host-visible endpoint is
a Unix socket in a private temporary directory. Temporary PostgreSQL18
connects via a private filesystem Unix socket bridge to the disposable
database, not a production socket. No host network interfaces modified.

HTTP/1.1 **and** HTTP/2 both passed 16 malformed POST mutation rejection
cases with task row/timestamp unchanged, including encoded slash, dot
segments, repeated slash, encoded static route letter, encoded question
mark/hash/NUL/backslash, raw semicolon/plus/ampersand and bulk-stop suffix.
Seven legal UUID representations (canonical, uppercase, simple, encoded
braces, encoded colon URN, fully percent-encoded canonical and URN) succeeded
through gateway on real stop/resume fixture, even with true query containing
encoded delimiters. Unauthenticated stop returned 401; actual numeric query
validation and static auth/health/worker protocol reads worked in both
protocols. Thus a standard gateway has the supported raw bytes needed to
prevent the known LWS pre-callback ambiguity without reinventing HTTP parsing.

This is a **proof of feasibility, not a production cutover approval**. The
conservative allowlist intentionally rejects percent-encoded non-UUID
dynamic path values (for example a device/provider/model ID containing
spaces/Unicode), so complete frontend/worker/internal route parameter
inventory and appropriate typed allowlist or audited route-specific
matcher are required before choosing the real policy. Validate static vs
dynamic route priority, all aliases, HTTP/1.1, HTTP/2/TLS/HTTP/3 as used,
uploads/streaming and all internal worker direct ingress paths. Deploy only
with a verified private backend boundary that cannot be accessed by
untrusted clients (not merely relying on optional proxy headers). The
direct raw-path acceptance gate remains failing for a standalone LWS
backend; no production configuration changed in this experiment.
## Legacy render device catchall: once-decoded advertised identity

Original Rust render_management_control_v1.rs::device_update uses a
Path<(Uuid,String)> catchall, exact advertised resource/capability device
identity, ≤256 UTF-8 bytes, locked row and disabled-device label set. The
frontend renderManagement.ts calls encodeURIComponent(deviceId). Real
Windows hardware discovery emits software:cpu, qsv:intel and nvidia:<uuid>.
On current verified 5429b916, paired real APIs demonstrated encoded
qsv%253Aintel should disable the literal advertised qsv%3Aintel but C disabled
qsv:intel instead. Similarly literal %2F selected slash identity, and lone
percent and Unicode/percent valid identifiers were rejected. LWS already
percent-decodes before route handling; C device_path_from_path decoded again.
Replace that duplicate decoder with existing ICU UTF-8 validation and exact
byte copy. Preserve canonical worker UUID and 256-byte business limit,
write/engine/auth gates, locked advertised-device comparison and label
transaction. No raw slash/dot ingress policy relaxation.

Dedicated render_device_path_differential.py against real Rust/C, random
ports, disposable complete PG18 and explicitly enabled isolated legacy
controls verified 12 advertised IDs disable and enable, all returned JSON
objects and stored labels exactly equal (colon, literal %, literal escape
spelling vs decoded other ID, slash, Unicode, punctuation and UTF-8 byte
limit). Unknown/overlength/invalid UTF-8/NUL/unauthorized requests rejected
without any task/worker row or timestamp mutation. Existing unknown-device
404 business detail prefix difference remains, not changed here. Debug C17
build, download progress unit and route audit passed. Direct LWS slash/dot
normalization remains production cutover blocker.

## Worker artifact route UUID and tuple UTF-8 extraction

Original `rust/src/remote_render/routes.rs::worker_router` mounts the same
GET `executions/{id}/artifacts/{role}` route under `/render-workers/v1` and
`/api/render-workers/v1`. `execution_artifact` extracts
`Path<(Uuid,String)>` before `enrolled_execution`, requiring a 64-hex
Bearer token, enabled enrolled worker and exact execution ownership before
checking running/uploading state and active lease, committed `RenderSpec`,
role or storage path. It streams the exact bytes and Range response with
content type/length, nosniff and content-range. Windows worker constructs
canonical execution IDs and roles from committed spec. Axum 0.8.9
`routing/url_params.rs` percent-decodes and validates UTF-8 of all tuple
parameters before `extract/path/de.rs` calls Serde `Uuid` visitor.
UUID custom errors are `DeserializeError` keyed by `id`, not an index.

Direct pre-edit isolated requests confirmed simple/braced/URN UUID forms
Rust 401 vs C 400, invalid UUIDs Rust exact `text/plain; charset=utf-8`
vs C generic JSON, and invalid UTF-8 role even with malformed *valid
UTF-8* id Rust rejects before UUID parsing and bearer validation. The
C GET artifact helper now uses existing narrow Rust-compatible UUID
validator and ICU UTF-8 iteration, retaining exact single-segment role
bytes unchanged after LWS decoding, and returns the Axum rejection
before auth. No changes to bearer/ownership/lease, committed spec, storage,
Range, worker mutations, router selection or raw ingress policy. Alternate
UUID worker actions remain separate. Direct parser normalizes raw encoded
slash/dot and cannot preserve arbitrary encoded role data; ingress cutover
blockers remain, including candidate typed role exception limited to
canonical execution IDs until separately qualified through proxy.

Dedicated `worker_artifact_uuid_differential.py` passed 212 exact real
Rust/C responses on both worker roots (nine UUID forms, authenticated full
and Range transfer, MIME/headers/bytes, absent/wrong owner, malformed
UUID and tuple UTF-8 errors, missing role, expired lease and unknown
execution). Full fixture execution row unchanged by reads/rejections.

## Worker execution heartbeat/progress and cancel UUID extraction

Original `rust/src/remote_render/routes.rs::execution_heartbeat` handles
both POST `/executions/{id}/heartbeat` and `/progress`, with `Path<Uuid>`
before `Json<ExecutionHeartbeat>` and credential checks. Native owner
lookup uses enrolled enabled worker hash, then checks bounded progress,
stage/control characters, locks assigned execution, validates fence,
running/uploading state and active lease. It renews 240 seconds and
updates progress/metrics in the transaction. Legacy `vrw_` credential
branch in `render_worker_wire_v1.rs` requires V1 control opt-in, exact
assigned owner, active state/fence/lease plus render job lease owner;
execution commit precedes related job progress/lease update, 180 seconds.
GET `execution_cancel` is read-only: native uses assigned owner, canceled
or paused execution/error, then task/workflow state (not lease expiry);
legacy uses assigned owner, active state, expired lease, canceled job,
terminal task except dubbed publish continuation. Windows loop posts
heartbeat then polls cancellation with same typed UUID; wire path aliases
are `/render-workers/v1` and `/api/render-workers/v1`.

Pre-edit real native tests reproduced valid simple/braced UUID paths
Rust success and updated progress vs C 400 with no progress update;
invalid UUID and UTF-8 gave Rust exact Path text error vs C generic JSON.
Completion unauthorized/invalid UUID had analogous mismatch, but changing
its path would enable receipt/settlement callbacks for new syntax, so it
is deliberately excluded until complete independent receipt/side-effect
qualification. This patch changes only three exact execution route
extractors before worker wire dispatch, reusing `read_uuid_from_path`.
Neither report SQL, credential/fence checks, business state, output,
body parser, worker action routing nor raw ingress policy is changed.
Existing C business-error detail and dynamically generated timestamp
spellings (`+00:00` vs Rust `Z`) are not claimed exact here; dedicated
fixture checks equal returned semantic lease instant to stored timestamp,
180/240-second renewal duration, exact other DTO fields and rejected
state/no mutation. All direct LWS raw-path normalization blockers remain.

Actual `worker_report_uuid_differential.py` passed 286 paired native and
286 legacy opt-in cases (572 total), on both worker aliases and seven UUID
forms. Successful heartbeat/progress returned equal non-clock DTO fields
and exactly stored renewal instant; native 240 seconds, legacy 180 seconds
with related job lease/progress update preserved. Malformed UUID with bad
JSON/absent bearer exact plain text before other extraction. No-owner and
wrong-owner 401 exact, stale fence/expired lease 409 status and full
execution/job snapshot unchanged. Cancel poll exact native and legacy
including differing lease-expired semantics. Separate isolated legacy
opt-in disabled check passed all 12 alternate/canonical report routes,
409 and no row changes (`--disabled-gate`). Existing protected read,
worker protocol/cancel and binary Range regressions, Debug C17 build,
download progress unit and route audit passed.

## Native worker failure: reject invalid empty fencing token

Original `remote_render/routes.rs::execution_failed` authenticates native
worker, validates failure detail, locks assigned execution, and fences
stopped acknowledgement and active failure. `service.rs::is_fence`
requires nonempty saved token before constant-time equality. Active
failure additionally requires running/uploading and live lease, refuses
an already committed uploaded asset; retry below five attempts commits
queued with cleared owner/fence/lease. Terminal failure commits execution
then `Scheduler::fail_external` verifies exact ticket, awaiting job and
running workflow, writes failure to job/workflow/task and durable event.
Both worker roots mount the same handler. `vrw_` legacy completion and
failure are not supported by original Rust native auth, irrespective of
legacy heartbeat write opt-in. The Windows caller posts failure with its
current committed fence; fencing status is consumed as worker stop.

C `worker_failure.c::vr_worker_execution_fail` implements the equivalent
assigned native worker join and locks but omitted the original nonempty
saved fence check. `vr_crypto_constant_time_equal` explicitly returns
true for length zero (valid general crypto equality behavior). Actual
pre-edit disposable canonical request with an owned active running row,
stored fence `''`, request fence `''`, Rust 409 unchanged versus C 200
requeued, cleared worker/fence/lease and wrote a failure message. Fix the
call-site guard only (`saved_fence_length != 0U`); do not change general
crypto comparator, auth, lease, SQL settlement or receipt. Both active
failure and stopped acknowledgment now require a genuine nonempty saved
fence.

Other observed canonical-path differences are **not** silently fixed or
claimed equivalent here. Rust valid retry committed queued state with
NULL worker/fence, then `ExecutionInfo.worker_id: Uuid` deserialization
returned 500; C acknowledged 200 with `worker_id:null`, empty fence and
no lease. Durable execution/job/workflow/task states matched. Keep C's
successful acknowledgment intentionally rather than reproducing the
post-commit reporting defect. Blank failure detail Rust400 vs C422; stale
fence both409 but different detail. Valid terminal failure gave both200
and same failed execution/job/workflow/task. Completion `{output:[]}` or
missing output Rust400 before authentication, C422 with valid credential
or401 without; failed/complete UUID alternative forms still differ.

Completion acceptance remains separate: `execution_completed` original
checks object/size, enrolled owner, fence/lease, exact uploaded asset or
pinned noop source, file presence/P2 SHA256 and storage ownership;
transaction locks task/workflow/job then execution, commits immutable
receipt, noop asset+storage refs where needed, then scheduler settlement
with exact external ticket and idempotent equal prior receipt. Completed
replay uses `render_events::completed_receipt` and retired historical
receipt checks; P2 settlement validates immutable spec and dubbing model
job state, workflow cursor/parallel policy. C `worker_completion.c`
contains corresponding ownership/transaction/replay/retirement/P2 logic,
but full paired canonical+alternate UUID receipt matrix, failure after
partial commit, invalid body and semantic error envelopes still need
qualification. No completion/failure route UUID extraction change or raw
path widening in this patch.

Actual `worker_failure_fence_differential.py` passed 72 paired cases on
both roots, empty fence for running/uploading/paused/canceled rows with
matching/wrong/no credential and retryable/terminal variants; rejects
left full execution/job/workflow/task/events/assets snapshot unchanged.
Wrong or expired nonempty fence still rejected. Valid stopped acknowledgment,
retry (intentional C200 vs Rust committed500), explicit terminal failure
and max-attempt terminal failure had the same stored semantic state.
Both legacy fail/complete routes rejected native-only auth even with
legacy write opt-in enabled, unchanged job/execution rows. Debug C17
build, download progress unit and route audit passed.

## Canonical render completion receipt and post-commit recovery matrix

`worker_completion_receipt_differential.py` qualifies the *completion*
callback after already committed upload evidence, not the upload/ffprobe
path. Using disposable full-schema PG18, synthetic binary bytes with SHA,
asset, storage object and workflow storage ref as the original upload
transaction would commit, no actual media/external publication, four modes
(noop, burn_in, historical soft_sub `.mp4`, P2 dub_burn_in) on each of the
native and legacy-named worker URL roots. Starts native-auth actual Rust
and C APIs on random loopback ports. All eight canonical combinations
passed identical normalized response/ledger projections; independent
fixture UUIDs/storage keys alone normalized. Wrong/no owner 401,
wrong/expired fence/lease or wrong asset/task status/ticket 409, full
execution/job/workflow/task/events/assets/ledger snapshots unchanged.
P2 changed file bytes rejected by SHA256 before commit; restored bytes
accepted.

Injected a scoped PostgreSQL trigger in each fixture that rejects only
that job's transition to succeeded, after the initial execution receipt
transaction. Actual both500 after immutable completion receipt persisted,
execution completed/progress100/no lease, with original job awaiting and
no P2 model state, event or next-stage write committed. Remove trigger,
retry same completion: both200, exact task/job/workflow/receipt/property,
P2 source/model/output columns and next stage, one event and storage ref;
noop one final asset. A duplicate callback leaves full database snapshot
unchanged. For uploaded modes, manually create the valid historical
post-GC receipt state (settled terminal workflow, clear uploaded asset
id, resource_retired marker, delete only fixture asset/storage ledger/ref
and synthetic file). Both accept matching explicit/omitted asset callback
without bytes, reject wrong asset and unequal stored job receipt unchanged.
This tests callback against simulated retired evidence, not physical GC
itself. HTTP malformed-body status/ordering and unknown role/raw ingress
blockers remain separate and production cutover remains unapproved.

### Complete callback UUID extraction (separate narrow follow-up)

After the canonical receipt matrix passed, route-scoped C change extends
existing `read_uuid_from_path` to `complete` only; original
`execution_completed` Path<Uuid> is extracted before JSON/owner. No
changes to `vr_worker_execution_complete`, upload, settlement, body,
credential or lease validation. Alternate forms run the identical receipt
matrix (`--alternate-uuid`): simple/braced/URN/uppercase/fully escaped
canonical and URN forms, real query ignored, and exact plain text on
malformed UTF-8/UUID before malformed body or bearer. Other legacy auth
refusals remain, failure/claim/log/worker heartbeat routes not widened.
Canonical/raw decoded separator and ambiguous dot path blocker remains;
this is typed parameter fidelity, not raw ingress qualification.

All eight alternate-form completion receipt/replay matrices passed actual
Rust/C, including fully escaped URN P2 under `/api/render-workers/v1`;
identical normalized receipts/results and no rejected row mutations.
Standalone expanded extraction check passed 36 exact malformed diagnostics
(32 malformed UTF-8/UUID before malformed body/bearer plus four valid
fixture UUIDs with encoded question/hash suffix rejected unchanged),
16 legacy alternate-form refusals 401 unchanged, both aliases. Debug C17,
download progress unit and 217-route audit passed.

### Failure callback UUID extraction (separate narrow follow-up)

After original failure fence/settlement qualification and separate
completion receipt matrix, pre-edit actual stop acknowledgment confirmed
simple/braced/URN execution IDs: Rust200 cleared owned stopped lease,
C400 left it active; malformed UUID/invalid UTF-8 Rust exact Path text,
C generic JSON. Original `execution_failed` extracts `Path<Uuid>` before
`Json<ExecutionFail>` and native owner/fence/lease checks. The GET/POST
worker dispatcher now applies the same existing `read_uuid_from_path`
only to `fail` as well. No changes to `worker_failure.c` empty fence guard,
body parser, bearer, row locks/receipt protection, retry/terminal settlement,
legacy control restriction or raw URI routing. Alternate fixture exercises
real query, empty/stale/expired fence, wrong/no owner, both stop states,
retry/explicit/max-attempt terminal failure, committed uploaded asset
refusal, malformed UUID/UTF-8 before invalid JSON/auth, valid fixture UUID
with encoded question/hash suffix, and legacy credential refusal. All
semantic body-status/detail and Rust post-commit retry500 vs safe C200
intentional difference are separate from this path scope. Production
raw-path separator/dot normalization blocker unchanged.

Actual expanded `worker_failure_fence_differential.py` passed 104 alternate
UUID + 76 canonical paired cases (both worker URL roots), and 36 exact
malformed path diagnostics before auth/body; full execution/job/workflow/
task/event/asset snapshots unchanged on denied paths. All eight alternate
UUID spellings exercised by valid acknowledgments/settlements, plus
wrong/no owner, empty/nonmatching/expired fence and immutable uploaded
asset refusal. Legacy credential native fail/complete refusal under
explicit legacy write opt-in remains. Debug C17, unit and contract audit
passed; no migration count change.

## Worker complete/fail JSON MIME admission before bearer/body

Original `remote_render/routes.rs::{execution_completed,execution_failed}`
extract `Path<Uuid>` then `Json<ExecutionComplete/ExecutionFail>` before
handler auth. Axum 0.8.9 `json.rs` checks Content-Type via `mime::Mime`
before Bytes/Serde; Rust `mime-0.3.18` distinguishes application subtype
`json` or suffix `json` and parses parameter grammar. Actual pre-edit raw
requests missing Content-Type, text/plain or malformed `application/json; x`
with valid owner/body got Rust415 exact text/plain unchanged versus C200
clearing stopped lease or committing noop completion receipt. Wrong MIME,
absent auth and malformed body Rust415 vs C401/422. Valid vendor `+json`
worked in both. Existing Bilibili-specific helper itself had 12 additional
classifier discrepancies against worker Rust (e.g. `application/json+foo`,
trailing empty parameter list accepted, whitespace around `=` or before
unquoted semicolon rejected, empty quoted value rejected). Do not change
that other adapter behavior or propagate its permissive MIME grammar.

The new scoped `worker_json_content_type` reuses the existing token byte
predicate, checks the original MIME subtype/suffix and parameter grammar;
only complete/fail invoke it after exact Path parse and before body/bearer
handler. Exact 415 plain text `Expected request with Content-Type:
application/json` (backticks in actual wire text). Body size/error and
other worker routes unchanged. No new general MIME policy; transport
header limits and raw path blockers remain.

`worker_body_mime_differential.py` actual 244 paired raw HTTP cases passed
on both aliases and both callbacks: 15 invalid MIME forms with valid
owner/body, absent auth/bad body and wrong owner/body; 14 accepted MIME
forms passed through to 401 on unknown execution/no bearer; Path<Uuid>
400 before wrong MIME; real valid vendor +json owner calls completed or
acknowledged stopped lease. Full execution/job/workflow/task/events/
assets/ledger snapshot unchanged on rejected requests. Debug C17 build,
unit and 217-route audit passed. Duplicate known struct field admission
was separately observed Rust422 vs C200 mutation and is explicitly a
separate guard/follow-up; malformed JSON detail/body status outside MIME
not claimed exact.

### Worker MIME raw Content-Type length and first-header hardening

Review found that generic LWS `copy_header` does not establish exact
copied length or exclude embedded NUL. Actual raw HTTP/1.1 before this
follow-up confirmed legal MIME prefix plus NUL suffix (`application/json`
or charset parameter) Rust transport400 unchanged, C200 cleared an owned
stopped lease **or committed a noop receipt**. The repeated Content-Type
case also differed: first JSON then text/plain/malformed/empty/JSON was
accepted by original Rust's `HeaderMap::get` first-header semantics while
LWS aggregated header failed the MIME parser. First invalid then JSON was
rejected by both.

Installed libwebsockets 4.3.5 documented `lws_hdr_total_length`,
`lws_hdr_copy`, `lws_hdr_fragment_length` and `lws_hdr_copy_fragment` APIs
were probed in an isolated API process using temporary LD_PRELOAD
instrumentation. Result: single NUL header reports full byte length and
copy length (aggregate contains original NUL/zero padding); repeated
headers have a comma-joined aggregate, with individually accessible first
fragment (including zero-length first field) and subsequent fragments.
Later repeated field with NUL is present in aggregate bytes too. Scoped
worker MIME admission now bounds aggregate length, demands exact copy
and terminator, rejects NUL/control anywhere in aggregate before selecting
first fragment, then demands exact first-fragment length/copy/terminator
and no NUL. Buffers initialized to sentinel, no reliance on C-string
length after possibly truncated copy. This preserves original valid first
header precedence without ignoring invalid bytes in later fields. Invalid
raw header NUL still differs at transport: Rust400, C scoped415; both
fail closed without mutation. Bilibili and other headers unchanged; no
claim raw ingress ambiguity or all transport limits are resolved.

Actual `worker_body_mime_differential.py --header-wire` passed 44 raw
valid-owner cases across both HTTP roots and callbacks, NUL in first or
later field never mutated execution/receipt; first invalid/empty then
JSON denied, valid JSON first plus later textual invalid/empty/JSON
accepted exact original semantics. Original 244 MIME regression, Debug
C17 build, download progress unit and route audit also passed.

## Worker complete/fail duplicate known struct-field admission

Original `ExecutionComplete` derives Deserialize for `fence_token`,
`output_asset_id`, `output`; `ExecutionFail` for `fence_token`, `error`,
`retryable`. Axum `Json` invokes serde derived struct deserializer before
handler bearer authorization; repeated known keys reject with 422 and
source position. Unknown keys are ignored and `output: Value` remains
arbitrary nested data. Actual raw before fix with correct first fence
and conflicting repeated fence produced Rust422 unchanged vs C200
clearing an owned stopped lease / committing noop completion receipt.
The wire function now checks only its exact three known decoded root
keys per callback after initial yyjson parse, before bearer dispatch,
using existing `vr_json_object_key_count` (each count is a single linear
scan; not O(n²) indexed traversal). No global duplicate policy, no
unknown/nested duplicate rejection, no extra parse, no changes to
fence/checksum/receipt SQL or body/type/size validation.

Intentional diagnostic difference: reject 422 with existing generic C
JSON detail rather than fabricate Serde exact text/line/column. Rust raw
malformed JSON400 vs generic C422 and missing/type field ordering remain
separate, not advertised as full wire parity. MIME/Path admission still
precedes duplicate checks. Actual `worker_body_duplicate_differential.py`
152 paired checks passed (both callbacks/aliases): every known field
conflicting forward/reverse/equal duplicates, escaped decoded key, tail
after 3000 ignored keys; valid owner/wrong owner/no bearer all422 and full
execution/job/workflow/task/events/assets/ledger snapshot unchanged.
Unknown repeated top-level and nested known-looking keys still successful
for authorized requests; nested output Value duplicate itself allowed.
Malformed JSON, bad MIME and bad UUID remain rejected without mutation.
Debug build passed; same final binary also passed 44 raw MIME-header and
244 MIME classifier/mutation regressions, unit and contract audit. No
production/route counts changes; actual source position precision not
claimed.

## Worker bearer raw header bytes and first-field authorization

Original `remote_render/routes.rs::bearer` uses first
`HeaderMap::get(AUTHORIZATION)`, then `HeaderValue::to_str` visible ASCII
(HTAB permitted) and exact native `Bearer ` + 64 ASCII hex. Native token
hash must match enabled enrolled worker, then execution ownership/fence
and lease. `render_worker_wire_v1.rs::token` uses same first field and
visible-ASCII conversion, case-insensitive scheme and `vrw_` token length
16..256, enabled original Python worker and revocation check; local
bootstrap uses same first header, loopback/private admission and exact
configured secret. The separate one-time `/enroll` route uses body token,
not bearer; this change deliberately leaves it and generic application
auth untouched. Original `execution_output_upload` extracts multipart
before native auth; actual callback flow auth/owner/lease before any
output FS writes. Existing differences in malformed JSON, Multipart
boundary ordering, and global raw ingress are independent.

Actual raw HTTP pre-edit: valid enrolled bearer prefix plus NUL suffix
Rust transport400/empty, C200 disclosed synthetic protected artifact
bytes and registered output metadata; same malformed header C200 cleared
paused failure lease and committed noop completion receipt. Partial
upload with same bad header opened a `.uploading` temp file in C before
body completion, removed on disconnect; original Rust created no file.
Valid owner first plus wrong/same second Authorization field Rust200,
C aggregate401; wrong/empty first then owner denied both. LWS 4.3.5
raw `lws_hdr_total_length`/copy/fragment instrumentation in an isolated
API verified full byte count with NUL, zero padding in aggregate, exact
first fragment and separately preserved second field including empty
first; NUL in later field preserved in aggregate. Temporary probe removed.

Scoped `worker_copy_authorization` validates aggregate bounds, exact copy,
terminator and NUL/C0/DEL exclusion, then exact first fragment; clears
aggregate credential bytes before retaining only first. First obs-text
becomes absent as Rust `HeaderValue::to_str` rejects it; later opaque
field doesn't override first. Missing/empty first continues to downstream
existing auth/body/query semantics. Malformed raw transport bytes fail
closed 401 at scoped C admission (Rust Hyper400). Uses only artifact,
output probe, upload preflight and worker wire dispatcher except body-only
enrollment, before service DB/FS access. No global raw-header policy,
worker UUID change, body/parser ordering change or auth/service SQL change.

Actual `worker_authorization_header_differential.py` passed 95 cases per
worker route root (190 total) plus six opaque-byte/scheme checks. Native
artifact binary and output probe identity, native/legacy cancel and legacy
probe, completion/failure/heartbeat/progress/log/worker heartbeat/claim,
legacy progress and local bootstrap all exercised with correct first
credential/duplicate later, NUL/control/incorrect/empty first. Rejections
left full relevant rows unchanged; valid original first authorized as
before. Regular enrollment with valid body-only token and absent bearer
still succeeds. Synthetic partial upload valid first duplicate creates
temporary file during the incomplete stream and both APIs clean on
socket disconnect; malformed/incorrect auth creates no temp and never
mutates execution row. No real media or ffprobe. Additional raw legacy
credential whose hash actually matches opaque first bytes denied by both;
later opaque duplicate ignored when first valid legacy mixed-case scheme;
native lower-case scheme denied. Existing duplicate body checks (152),
protected read/worker/14 Range/missing regressions, Debug C17 build,
progress unit and route audit passed. Body-only enrollment malformed
raw HTTP and global transport/header limits, multipart Content-Type/body
boundary validation remain distinct ingress acceptance work; no general
header or production safety claim.

## Partial YouTube browser GET wildcard refusal

Original `api.rs` browser `/api/v1` legacy-protected router uses outer
`authorize` (browser internal token or admin authentication), merges
`browser_gateway_v1` catchalls, not an external proxy. `decode_path`
once per segment rejects encoded slash/backslash/percent, dot segments,
control/invalid UTF-8; `legacy_allowed` GET YouTube permits only the exact
`/youtube/sources`. Even though the inner `youtube_sources_v1::router`
has per-id GET, browser does not allow it. Dispatch keeps ORIGINAL URI,
method/query/headers/body to the fixed local `legacy_contracts::service_router`
with extensions cleared. There is no configurable upstream URL, HMAC
outbound request, arbitrary route forwarding or platform network call in
this read. `youtube_sources_v1::list` is SQL read using typed SourceRead
ordered by created_at DESC, query ignored. Existing C concrete native
adapter already handles `/youtube/sources` by same SQL; route specificity
wins over wildcard. Standalone `service youtube-ingest` original Rust
`legacy_service_v1::Boundary` requires derived HMAC `v1.` + SHA256 label
`videoroll-internal-service:v1` with nondefault secret and exact per-role
catalog allowlist. C standalone boundary stays separate, browser HMAC
not accepted as administrator auth, browser token not a service HMAC.

Pre-edit actual populated list both200 except five typed timestamp
spelling gap (UTC Z vs PG +00:00). Authenticated ordinary unsupported
GET `/youtube/sources/{id}`, `/scan`, `/ingest`, unknown and decoded
invalid `%3F/%25/%FF` Rust404 `youtube browser operation not found`, C501.
Scoped C only returns same 404 for this exact GET wildcard after browser
authorization; never admits a new path or runs an upstream request.
Catalog GET wildcard moves not_started -> **partial**, inventory_only,
not implemented or verified. Standalone and all write routes unchanged.
`youtube_gateway_get_differential.py` actual four processes (isolated
Rust/C API and standalone YouTube roles, random ports/full PG18) 46
cases passed canonical list semantic projection (dates temporarily
normalized explicitly), current order/query/fallback URL/scan lease,
normal wildcard denials before/after auth, external-looking string denial,
role/HMAC/other-service fences; source/task/ingested rows unchanged.
Debug C17 and 217-route audit pass.

Actual raw ingress blocker remains: both browser `/api/v1/youtube` and
standalone `/youtube` scopes, `%73ources` (encoded static segment),
`sources%2F..%2Fsources`, `./sources`, `//sources` original Rust404 while
LWS normalized C200 list. The original browser `%73ources` is allowed
by decode/allowlist but dispatches original raw URI, inner static route
404 empty; standalone exact raw route HMAC boundary rejects 404 JSON.
Known eight mismatches logged by fixture, optional
`--require-raw-path-fidelity` deliberately fails until ingress qualified.
Do not reconstruct raw target from decoded path; tested first-ingress
raw policy/direct bypass still required. No production config or new
external network access, root bare `/youtube` fallback discrepancy not
in wildcard scope. Typed list UTC projection separate follow-up.

### YouTube source list typed UTC dates (separate read-only DTO fix)

Original `youtube_sources_v1.rs::SourceRead` declares five Chrono
`DateTime<Utc>` date fields (last scan started/finished, last nonempty
scan finished optional; created/updated required) and `list` serializes
rows directly in descending actual created timestamp. Pre-edit actual
browser and standalone HMAC list output was identical except JSON
PostgreSQL `+00:00` vs Chrono `Z`. C `vr_youtube_sources_list_json` now
projects only these five fields in the list wrapper using UTC and 0/3/6
fractional digits, preserving nulls, SQL ownership/scan state, and raw
timestamptz ordering. Shared `source_fields_sql` used by create/patch
receipts remains unchanged; no mutation, DB schema, auth, route count
or external action changed.

Actual four-process `youtube_gateway_get_differential.py` rerun passed
46 cases with **no timestamp normalization**, 3 populated fixture rows
(0/3/6 fractional precision, nonzero timezone offsets, optional null,
source fallback/custom URL, active/expired/absent scan lock, query
ignored, descending actual UTC order) and two empty-list exact cases
browser/internal after deleting only synthetic rows. All read snapshots
unchanged, normal wildcard refusals and HMAC isolation exact. Eight raw
static/dot/slash alias blockers deliberately still reported. Debug C17,
download progress unit and 217 route audit passed. GET wildcard remains
partial, contract inventory_only; concrete GET list already implemented.
