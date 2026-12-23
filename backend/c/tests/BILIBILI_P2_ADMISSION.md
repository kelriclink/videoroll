# Native Bilibili P2 admission (partial)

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

Run the actual paired private synthetic PG18 fixture:
```sh
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/bilibili_p2_admission_differential.py --fixture-netns'
```

PG is on a bind-mounted private Unix socket with Docker --network none.
Actual Rust API is straced to assert one executable and no external connect.
Synthetic v2 storage records require no media file for this native branch;
no worker is run. A pre-edit 31-case baseline collected actual Rust responses.
Observed initial 16-way stress (2 C, 14 Rust): 14 total success, 2 Rust
HTTP500; both C calls succeeded. Rust pool max_connections=12 and saved()
uses another pool connection during a locked transaction; pool starvation
is a hypothesis, not a proven cause. Six-way exact and optional larger
stress qualify separately; do not intentionally reproduce a Rust 500.

Final actual paired qualification (exit 0): C-first and Rust replay,
parallel_echo without SRT, distinct failed retry reference replacement,
six mixed identical responses, cross-task same-AID 200/409 race,
immediate and deferred ref-trigger rollback (500, entire fixture unchanged)
and recovery, held legacy proof (501 unchanged). Optional --stress16 final
run (exit 0) returned 2 C200, 11 Rust200, 3 Rust500; both implementations
replayed exact same receipt after stress with attempt=1 and one durable
reference. Debug C17 build, 217-route audit and download progress regression
also passed. No production process or database was touched.
