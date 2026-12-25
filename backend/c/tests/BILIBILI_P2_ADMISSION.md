# Bilibili P2 durable admission: modern fixture and historical record

## Modern fixture (B84)

The old direct runner `bilibili_p2_admission_differential.py` is retired:
executing it exits nonzero with an explicit pointer to
`bilibili_historical_p2_admission_differential.py`. Its helper functions and
historical main are retained as source; the modern fixture borrows pinned
seed helpers only, never the old main.

Use the modern fixture only through the reviewed isolation supervisor:
matching C and genuine Rust API binaries with independently verified
SHA256, exact source/eight borrowed helper fences, disposable cached
pg18 on a unique owned Unix-socket bind and Docker network none, and a
distinct loopback-only/no-route network namespace plus recursively private
mount namespace. The supervisor supplies `--fixture-netns`,
`--parent-netns`, `--rust`, `--rust-sha256`, `--c`, and
`--c-sha256` to the fixture, checks resource floors, exact owned process
identity/trace and cleanup, and retains any uncertain evidence root.
Do not invoke the old runner, use a production database, or start a Worker.
No live platform upload/edit, real media decode, model, account or
provider execution is part of this test.

B84 adds historical admission under the existing native-only triple gate,
ambiguous native namespace proof and original-layout no-follow hash/pin
admission, with explicit shared C capacity-two overload 503/retry hold.
The modern fixture also contains the earlier native-specific guards,
retry replacement and immediate/deferred rollback regressions; generic
typed error body details and the optional legacy 16-way stress are not
qualified as exact parity. See `../MIGRATION_PLAN.md`, B84, for the
exact completed test evidence and the boundary of the admission-only
inventory status. Final expanded private actual
`wc_job_wibpm-sBgFq7V8X8` exited 0 with empty stderr: 53 historical
HTTP/full-ledger pairs, 13 native proof pairs and the remaining native
legacy-regression groups, including same-AID one-winner race and
immediate/deferred rollback followed by retry. Historical and native
3-Rust/3-C each had five exact successes plus one C-only busy 503 and
idempotent retry; both 4-Rust/2-C groups had all six exact. Deterministic
capacity overload and archive-lock checks passed, private trace/cleanup
and exact source/artifact/helper fences verified. The typed-body detail
hold and untested optional 16-way stress remain as above; no Worker or
external operation was qualified.

## Historical pre-B84 result (partial at the time)

Source comparison before implementation: Rust `bili_p2.rs` AppendRequest,
trim_title, receipt_aid, verify_dubbing, enqueue, get, process/resolve;
historical_p2_append.rs enqueue/evidence; historical_p2_render::enabled,
render_management_read_v1::native_management; storage.rs task_asset_key and
verify_original_read; publish_meta::saved, publish_platforms::enabled,
legacy_contracts::read_task/TASK_VIEW; operation inbox/dubbing/P2 migrations
20261123000023, 20261123000026, 20261123000027, 20261125000041 and storage
reference fence 20261121000002; old p2_isolated.sh; frontend api/publish.ts
append call. This is an admission endpoint only, not the P2 worker.

POST /tasks/{task_id}/publish_jobs/{publish_job_id}/append_p2 handles native,
Rust-owned task-scoped v2 asset proof, confirmed single-part P1 receipt,
current raw/SRT (or parallel_echo), platform gate, archive advisory fence,
bounded metadata title, same-intent replay and failed retry. Publication
operation and P2 asset reference are committed together, not a new task or
publication job. Original P1 receipt, task, subtitles and other asset records
are not edited. No network/platform calls, model, credentials or worker in
the admission. Asset/object shared locks and repeated proof check under task
lock are stricter than Rust. A changed prior aid is conservatively held.
The worker is bounded off-loop, SQL statement timeout is five seconds.

Held: historical enabled append, original-layout hash/pin verification,
ambiguous v2 ownership, detailed Serde typed-body diagnostic text, very large
metadata/receipt input, and external execution of P2 including its declaration
and owner-side verification. The raw encoded slash/dot ingress hazard and
general HTTP framing gaps still block production cutover. No change to
production or worker. Do not infer contract_verified from this result.

The historical runner used a bind-mounted private Unix socket with Docker
network none and straced its Rust API. Its direct invocation is deliberately
removed here; follow the modern supervisor and fixture above.
Synthetic v2 storage records require no media file for this native branch;
no worker is run. A pre-edit 31-case baseline collected actual Rust responses.
Observed initial 16-way stress (2 C, 14 Rust): 14 total success, 2 Rust
HTTP500; both C calls succeeded. Rust pool max_connections=12 and saved()
uses another pool connection during a locked transaction; pool starvation
is a hypothesis, not a proven cause. Six-way exact and optional larger
stress qualify separately; do not intentionally reproduce a Rust 500.

Historical actual paired qualification (exit 0, before B84): C-first and Rust replay,
parallel_echo without SRT, distinct failed retry reference replacement,
six mixed identical responses, cross-task same-AID 200/409 race,
immediate and deferred ref-trigger rollback (500, entire fixture unchanged)
and recovery, held legacy proof (501 unchanged). Optional --stress16 final
run (exit 0) returned 2 C200, 11 Rust200, 3 Rust500; both implementations
replayed exact same receipt after stress with attempt=1 and one durable
reference. Debug C17 build, 217-route audit and download progress regression
also passed. No production process or database was touched.
