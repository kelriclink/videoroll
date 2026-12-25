# B79 standalone subtitle-job durable admission

Original source reviewed: `subtitle_jobs_create_v1.rs::config/create`,
`legacy_contracts.rs::read_task/TASK_VIEW/V1Task`,
`storage.rs::task_asset_key/verify_original_read`,
`task_manual.rs::SubtitleAction/subtitle_config`,
`subtitle_resume_v1.rs::prepare`, `subtitle_retranslate_v1.rs::schedule`,
`social_publish.rs::validate_after_render/mixed_enabled`, native asset
proof and provider resolution, `scheduler.rs::restart_at_inner`,
`requested_settings_match/insert_job/workflow`, `domain.rs::WorkflowInfo`,
existing browser gateway/legacy HMAC guard, schema views/triggers and
existing C request/admission and B74 differential. Original endpoint admits
a durable subtitle job; it never executes the subtitle worker. The worker
is deliberately not part of this migration or isolated test.

The original standalone body is serde_json Value (last decoded duplicate
keys win). Mode0 exclusively normalizes bounded input using the existing
last-key normalizer; other action modes keep their parser. Runtime profile,
mandatory storage key, terminal/task visibility, active original subtitle
job, exact current raw key and original asset verification are retained.
Use the existing V1-visible and Chrono timestamp query in mode0; invisible
legacy tasks cannot leak an active job receipt. Invalid selective base
Value type follows original create: parse indices and defer base type
validation until after task, legacy reuse and exact raw validation; existing
mode1–4 parser behavior remains unchanged. Canonical POST now explicitly
checks JSON media type through existing HTTP helper.

Standalone restart's prior opaque configuration is qualified for decode
before any active settings comparison/new generation, after the original
unknown/other running/paused conflict precedence. Requested settings are
compared with decoded typology (integer vs float) and nested subtitle/render
subset, not PostgreSQL's numeric equality. Original prior scalar/array/JSON
null stays intact; ordinary standalone clears old execution policy, whereas
selective mode0 delegates the original aligned snapshot preparation and
retains other source config while applying exact scheduler top-level
cleanup and nested merge. The new standalone-only create SQL uses
operation-key idempotency, keeps the workflow accepted even if the job is
suppressed, updates task and restart event in one transaction. After commit,
read accepted WorkflowInfo qualification and latest subtitle stage receipt
as two separate queries, never guess pending from insert. Ordinary failed
is a 200 receipt; selective failed is 409; missing stage is original
generic unavailable 502, even if workflow was committed. Existing modes
1–4 keep their prior insert/receipt behavior (B74, B76, B78 are separate).

Bounds and holds: existing safe file checks and stronger C task-lock fence
retained; 2MiB request, 127 enclosing containers, 4MiB prior configuration
projection, conservative extreme numeric holds, 64KiB effective override.
Malformed JSON still differs in original Axum diagnostic text, original
multiple-invalid-field ordering and pathological numbers/Unicode outside
exercised inputs are not a full serde equivalence claim. Existing mode0
synchronous DB/file admission lane and raw-path libwebsockets normalization
remain cutover holds. No new raw alias, wildcard, service role, auth
relaxation, schema or external provider/Worker/renderer enabled.

The new actual canonical browser+standalone HMAC differential uses exact
Rust/C artifact hashes, source fences and existing isolated helpers from
B74/B75: private net/mount (parent/PID1 distinct, no propagation, lo and no
routes), numeric loopback http.client only (no redirects/proxy, reject any
Location/3xx, capped response and missing MIME preserved), pre/post exact
HEAD+dirty diff and wire+artifact hashes, prior original Rust closure and
four borrowed helper hashes before import and after execution, disposable PG with exact random name/label/id/network/bind/absence,
synthetic root-owned process and per-listener temporary storage only.
Independent stop/group and traced PID/TID absence, exact exec+Unix PG
connect trace, all-table read-only digests and owned inode cleanup;
retain evidence if uncertain. No mock model or provider call, actual
media/audio, Worker, real platform account, host device or production DB.
Positive fixture: duplicate keys, manual defaults, explicit options, auto
origin or created_by/default overrides, scalar/array/null history, old
layout digest, verified historical resume, explicit after_render admission,
selective aligned snapshot. Full task-local workflows/jobs/events/assets/
ownership/legacy rows and no publication rows, concurrent replay/new
requests, terminal/visibility/legacy/current asset/setting guards, malformed
content-type/status, exact unchanged whole tables on refusals, trigger
failed/missing receipts for ordinary and selective modes, invalid task Chrono before writes and invalid WorkflowInfo Chrono after commit (separately counted genuine Rust disconnect with bounded fresh overflow log category, or actual Rust HTTP500 if emitted; C actual500, unchanged pre-read rows, committed full postcommit ledger and unchanged replay, health; no fabricated exact pair), immediate/deferred rollback. Runtime/provider
validation is synthetic and read-only, no real endpoint is contacted.

The explicit mode0 after_render admission additionally matches Rust
`PublishAllRequest` typed Value projection: exactly thirteen fields,
unknown/wrong types rejected, missing Options null, maps empty, flags
false, video_parts empty and empty video/cover keys null; provided UUID
spelling, platform order and raw validated metadata/options retained.
The bounded mutable writer passes JSONB (not a string-order comparison).
The actual fixture checks omitted versus explicit defaults and mutual
unchanged active replay, duplicate decoded keys, raw values, refusal
types/options and separate native-mixed-disabled admission with sequential
listener quartets (no more than four listeners). Both old and replacement
quartets are traced and independently stopped; uncertain shutdown is not
signalled again.

## Qualification

- Exact private source base `bdb106c93c770d479385cdef8261ff5a87958eab`;
  tested pre-status dirty SHA256
  `f264cf2220f0ba0e3d9cc03661965cd8f1e0e2f312df9590a647826a3c657317`.
  Independently reviewed runtime request SHA256
  `c9798e5c9eeeb45a0ec95c5ebc45ccfedda418d3dc3349bcf51c7dfac9646d01`,
  retained fixture SHA256
  `c0897a55266cb201077951f7d63844282348d1737cdc36e6ec099a29b5629b4a`.
- Full offline Debug C17 backend build `wc_job_rF4tTjJe-auKMyvG`,
  terminal0, static pre-status route audit 217/158 implemented/39 partial/
  20 not started/0 contract verified on its private base. Executable SHA256
  `69d1d8f70c988112971b0354288c54d6f2e50d939ec3b70641b8b9b49bbb2e3e`;
  original Rust `8c265a10d8cf5ad646abe5a055201677ab93a3a2` executable SHA256
  `9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`.
  Original source delta is unrelated Bilibili-only; relevant closure and
  borrowed fixture hashes fenced before and after.
- Actual isolated terminal0 `wc_job_cM4um3lruplte5Mf`: 20 complete positive
  groups across actual Rust and C browser/HMAC listeners, 37 exact
  unchanged refusals, active/receipt/rollback/concurrency checks with
  full task-local ledger and no publication rows. Six real Rust Chrono
  overflow disconnect holds (zero actual Rust HTTP500 for those cases),
  C actual500 and health/whole-ledger invariants; not fabricated matching
  pairs. Fresh owned PG, process/trace and temporary root cleanup verified
  separately; five earlier synthetic error-evidence roots retained without
  modification. Earlier fixture ordering/argument/expected-status and
  actual publish projection/writer discrepancies corrected and rerun.
- Independent exact final source and actual result review authorizes only
  POST /subtitle/jobs from partial to implemented, retaining
  inventory_only. This is genuine durable admission coverage, not Worker
  execution, live provider/model/render/publication/media, full typed
  malformed/edge parity, arbitrary historical DB data, raw ingress
  qualification, production cutover or contract_verified. Combined route
  counts are audited from the integrated current main, not recomputed
  using the stale private base.
