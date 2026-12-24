# Fixed test-only direct SAU native intake

Source reviewed before implementation: Rust sau_publish_native_v1.rs
PublishRequest/InputRef, metadata normalization, validate_ref, receipt,
publish and enqueue; sau_account_native_v1.rs authentication/router and
SauState native flags; sau_worker_native_v1.rs native enqueue; login
ensure_not_logging_in; bilibili_batch_reconcile_v1.rs keys, AppError status,
original SAU isolated tests and schemas. C prior social_publish_read and
mixed admission fixture are distinct; neither owns this standalone intake.

This is **not an installed executable or HTTP handler**. C driver accepts only
a fixed Xiaohongshu synthetic empty-secret account, fixed metadata, fixed
task-derived storage video key, no cover, native dispatch only. Optional explicit
batch accepts just the fixed single canonical target list (and rejects one
known other-target list); arbitrary target shapes return 501 before writes. The
original Axum example mounts only the real account router with fixed synthetic
HMAC and native publish enabled, no checker, login, browser, worker or process
startup. Both require owner-only private fixture root, exact dummy Unix PG
URI and marker, loopback-only namespace, no ambient PG*; C also checks exact
Unix socket with no-follow directory opens. The fixture provisions Docker
PG18 with --network none, disposable root and socket, and proves via strace
only fixed executable plus exact PG Unix connections. No production or
external platform calls.

Build original example using the isolated cargo target directory:
    cd rust && cargo build --offline --release --example sau_intake_fixture --target-dir .deps/sau-intake-target
Build C test target (EXCLUDE_FROM_ALL):
    cmake -S backend/c -B backend/c/.deps/cmake-debug
    cmake --build backend/c/.deps/cmake-debug --target vr_sau_direct_intake_driver -j1
Run in private namespace:
    unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=$PWD/rust/.deps/sau-intake-target/release/examples/sau_intake_fixture python3 -u backend/c/tests/sau_direct_intake_fixture.py --fixture-netns'

Actual baseline exit0 and paired suite exit0: new standalone receipt and
full normalized DB task/asset/job/native outbox/inbox rows; identical
cross-Rust/C replay and original no-op, historical never-started repair,
started/unknown/published no re-dispatch, non-Rust owner/unlicensed/canceled/
missing video refusal exact status/body with unchanged DB. Assert original
7-day inbox reference deadline before normalization. Baseline original-only
also verifies successful published receipt copying to a new batch without
outbox. Additional explicit batch Rust/C oracle: same original source/protocol and
fixture guards. Batch is locked after task and before account; exact target
identity admitted; same-batch receipt priority wins over a newer other-batch
receipt; submitted/published copies preserve history without dispatch;
unbound unknown or submitting rows rebind and only never-started/unleased
submitting repairs dispatch. Mixed rebinding and new mixed admission,
unresolved other batch, unrelated fixed target and another-task batch are
exact no-write refusals. Malformed targets remain fixture-held 501 (no claim
of Rust exact error parity for these). Full normalized rows compared across
new, copy, submitted, rebind, repair and priority; only synthetic IDs and
wall-clock timestamps normalized, with original inbox deadline asserted.
Six simultaneous mixed Rust/C requests (three each) for both no-batch and
explicit batch converge to one exact receipt/job/outbox/inbox, with original
task status distinction. Injected immediate outbox failure and deferred
inbox commit failure both return 500 in both engines and leave exact
pre-request DB rows unchanged. Successful full suite exit0.

Arbitrary typed payload, credential/auth HTTP, multi-platform, broader
expected-target validation and legacy collision/recovery remain outside
qualification; runtime remains unchanged and route coverage not advanced.
