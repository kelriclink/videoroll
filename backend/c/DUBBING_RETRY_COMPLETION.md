# Dubbing retry completion candidate (B81)

Source-first comparison: `rust/src/task_manual.rs::retry_dubbing/read_task/response`,
`rust/src/media/dubbing_handoff.rs::retry_render_only` and corresponding
`dubbing_handoff_test.rs`; `rust/src/storage.rs::checked_key/sha256`,
`media/dubbing.rs::pinned_provider_for_workflow/echo_selected`,
`scheduler.rs::restart_dubbing/restart_at_inner/requested_settings_match/insert_job/workflow`,
`bili_p2.rs::receipt_aid`, `maintenance_publish_timeout_v1.rs::publication_fence`,
canonical operation/renderer/storage migrations, original `src/web/src/api/tasks.ts::retryDubbing`.
The prior C implementation qualified only ordinary prepublication retry and
conservatively rejected both an existing render-only execution and a
post-publication retry. This draft completes those two admission branches.

The existing bodyless authenticated API and bounded off-reactor retry slot
remain; no new route, authentication, provider dispatch or ingress trust.
The configured storage root is passed to the deferred retry. A selected
render-only execution never falls back to new synthesis: bounded complete
render spec/identity is detached from libpq before filesystem operations,
then six ordered original content proofs use the existing relative-key
regular-file no-follow FD reader and cancellation-aware streaming SHA-256.
The original task/workflow/job/execution lock order and immutable ticket/spec
check are preserved; active replays return before failed/lease/upload/
publication/latest-current-asset/ref fences, but only after the six hashes.
Newly requeued renders extend the six exact pinned live object retentions,
reset the original job/execution/task/workflow fields (including render
started_at=now(), not NULL, equal to that transaction's updated_at) and
insert only the original render.p2_requeued event in one transaction, then look up the
real postcommit receipt. Cancellation rolls back incomplete work. No media
decoder, file write or replacement render/model process is introduced.

Postpublication retry requires exactly one confirmed native single-part
Bilibili P1 with typed bool/integer/string receipt validation plus the
original append, publish, social and workflow blockers. It retains the
published task, clears stale object config, preserves scalar/array/null
config as Rust does, freezes the original P1 ID, sets auto-append only
when previously true (and exact null manual key), and sets parallel_echo
only for explicit configured index-echo. The initial provider pin selection
is unchanged and still precedes scheduler admission. No append intent,
external publish job, account use or sidecar dispatch is granted here.
The existing worker is outside this endpoint.

Fixture `tests/dubbing_retry_completion_differential.py` uses exact
reference/runtime binaries, cached no-network private PostgreSQL via an
owned Unix socket, distinct loopback-only network namespace, numeric
canonical HTTP and no redirects, bounded responses and traced API-only
processes; runtime/provider pin directory and all six small hash inputs
are fixture-owned synthetic files. Tests cover render reuse and physical
ledger projection (operation_inbox, pipeline_runs, render_executions,
storage objects/refs, assets, publication, events), six corrupted proofs,
missing/symlink and shape refusals, stale/current-state blockers, active
replay precedence, concurrent original/C requeue, rollback; ordinary
pin/alias/control/default/quality/replay; one P1 typed receipt, false/true/
nonobject prior append config, echo on/off, active/append/social/publish
fences and actual missing job receipt after commit. The two older partial
fixtures' obsolete hard-refusal expectations are updated without
executing their legacy harnesses. Migration31 reference deadlines are
explicitly normalized as seven days, not dropped; six retention extensions
are exactly two days from the requeue transaction clock. Two invalid persisted
Chrono task/workflow timestamps are conservative original-panic/C500 holds,
with fresh owned logs, unchanged ledger and health on both sides. Cleanup
registers each new API immediately, stops/reaps each owned process group
only while its original session/group/starttime/argv/netns is verified,
never signals an already reaped numeric group, traces exact commands and only
private PG connects, verifies exact owned PG label/mount/ID and absence,
checks fixture root inode/type/UID/GID/mode, and retains root on cleanup uncertainty.

## Verified result

Private candidate base `ad013d4e01cf8eed61ccea16c37107c1f4de7d4c`,
independently reviewed source before inventory promotion SHA-256
`4f0a706ca671fcef568dd96282605a31352b66c5af5c0b9af646bf0e15f7dd7d`,
stable patch `49ff0c993068275025d077273ab65835f2cdbb70`. Offline Debug C17
`-j1` build `wc_job_7xoIpkyHBs9T0cUe` exited 0; three Python fixture
AST checks and 217-route inventory audit passed, C executable SHA-256
`ac0af159c1aa1bb42c9491d6af81ccc63235aa2188b2e8e27a50b9e9fea8c78c`,
original Rust executable SHA-256
`9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`.
Actual isolated `wc_job_01Wy05Zztkafn2_s` exited 0, stderr empty:

* Exact positive render retry physical ledger, all six original proof
  hashes, ordered failures, replay-before-fences, cross-runtime concurrency
  and transactional rollback.
* Ordinary provider pin/default/alias/control/serde/quality/replay regression.
* Two invalid DB Chrono safety holds: original disconnect versus C500, both
  unchanged ledger and healthy; not exact response parity.
* Postpublication exact typed single P1, failed/missing fences,
  append/social/active blockers, true/false/string/nonobject
  auto-append and echo, committed missing job receipt.
* Exact source, helpers and binary pre/post fences passed; all owned runtime
  groups, private fixture directory and no-network PG traced and removed.
  Separate read-only absence proof found no matching candidate executable
  process, owned fixture directory or private PG container.

The sole `POST /tasks/{task_id}/dubbing_jobs/{job_id}/retry` admission
row advances partial to implemented in JSON inventory/generated C, still
inventory_only. This is durable admission only, no Worker, actual render
execution, real media, account/provider operation, model inference,
external publish dispatch or new append intent. Existing conservative
bounds for extreme persisted JSON, ordinary synthetic provider pin/control
file bounds and nofollow policies, normalized raw ingress, and invalid
database Chrono handling are not whole-contract parity. Historical raw-path
audit remains at its declared baseline. No production deployment.
