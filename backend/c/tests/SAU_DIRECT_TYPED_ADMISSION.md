# Dormant canonical typed direct SAU admission subset

Source-first comparison: original sau_publish_native_v1.rs PublishRequest,
InputRef, checked_key, normalize_meta, receipt/read_receipt, publish and
enqueue; sau_account_native_v1.rs router/auth/native flags, native worker
enqueue, ensure_not_logging_in, AppError, original schema and
sau_publish_native_v1_isolated.py, previous fixed no-batch/explicit-batch
fixtures and C subtitle request tag checks. No external call in admitted
Rust branch. The C module is linked into vr_services but not referenced
from runtime/HTTP. Only the existing private synthetic driver invokes
it with --typed and a full request JSON.

Scope: canonical path xiaohongshu/kuaishou, native-only no batch, actual
task/account IDs, media reference defaults/storage/s3 and optional cover,
actual metadata title/desc/tag normalization and platform_options. Typed
UUID uses shared UUID parser/formatter, storage key uses shared UTF-8
normal-component validator. Metadata trims Unicode whitespace using
existing helper and folds ASCII tags exactly, supports signed/unsigned
integer text and comma/fullwidth-comma tag lists. Nested options retain
integer Value and object/array shapes. Raw numbers are inspected before
conversion; float/exponent/negative zero, out-of-range, duplicate JSON
members, embedded NUL, depth >64, oversized request or non-ASCII tag
folding are conservatively held 501. Douyin normalization, noncanonical
path aliases, arbitrary batches and unsupported typed/extractor shapes
are also held, not claimed as exact Axum status/body parity. Canonical
semantic validation errors from original matched exactly in tests.
Allocation or database error returns 500; no success is reported after
failed commit. No credential is read, decoded, or logged; caller must
provide separately authenticated native-only admission capability.
No route or catalog status change; no Worker or live platform operation.

Dormant transaction follows task ownership/lock, account platform/active/
check-state/lock, pending browser login, prior active receipt ordering,
native-only dispatch repair and collision guards, mixed ownership, canceled
task, actual video/cover ownership, original job/meta/outbox/inbox,
task update only if not published, original receipt response, commit.
Prior receipts are found before checking actual media ownership, after
syntax validation. Never-started/unleased submitting is the only repair.
Legacy outbox/inbox ownership mismatch rolls back; not publish execution.

Test reuses exact original no-worker router build:
    export VR_SAU_INTAKE_ROUTER_BINARY=/path/to/private/rust/example/sau_intake_fixture
    export VIDEOROLL_RUST_TEST_BINARY=$VR_SAU_INTAKE_ROUTER_BINARY
    cmake -S backend/c -B backend/c/.deps/cmake-debug -DVR_WITH_BACKEND_LIBRARIES=ON -DCMAKE_BUILD_TYPE=Debug
    cmake --build backend/c/.deps/cmake-debug --target vr_sau_direct_intake_driver -j2
    unshare -n -- sh -c 'ip link set lo up; python3 -u backend/c/tests/sau_direct_typed_differential.py --fixture-netns'

Actual final suite exit0: five new/replay pairs including arbitrary video
and cover keys, both platforms, S3/default, alternate UUID, metadata and
nested integer options, original published task preservation; four
historical repair/no-repair paired histories with full normalized DB row
comparison; one original-created prior receipt stable without video
ownership. Twenty-one exact refusal scenarios with no writes (initial
15 + inactive, invalid, login busy, mixed-new, legacy dispatch and inbox
collisions). Five unqualified input holds before mutation. Six simultaneous
mixed Rust/C callers converge to exact identical receipt, one
job/outbox/inbox. Immediate outbox and deferred inbox commit failures,
both languages, preserve exact pre-request rows. Only synthetic IDs and
wall-clock timestamps normalized in full DB comparison; seven-day inbox
reference deadline asserted. Guarded private PG Docker network none,
owner-only /tmp root exact Unix socket URI with marker, fixed original
synthetic HMAC router, loopback-only namespace; trace verifies each
execution sees only the disposable Unix socket, no worker/network or
real credential. Prior fixed driver entry remains unchanged.

Independent review hardening: require every original typed request field
(including required meta/video and optional cover/batch UUID) before
handler semantic mismatch/force retry checks. Unqualified Axum extractor
errors are held 501, not falsely matched to a later handler response.
The dormant transaction uses 5-second per-statement and 3-second lock
limits, not a total transaction deadline; these are safety bounds, not
Rust waiting-time parity. Account name and existing operation key are
bounded at 4096 bytes. Receipt guard runs after repair but before commit:
full historical response_json SQL NULL or valid bounded integer Value is
allowed; actual depth >=128 or definitely overflowing 310+ decimal digit
integral magnitude is refused 500, after rolling back any earlier enqueue.
Intermediate values (including 2e308, which may be original 500), fractional
or otherwise ambiguous numeric serialization, and excessive response/receipt
size are 501 no-write holds. Do not claim exact behavior for these held
values. Chrono started_at is considered only for submitting jobs;
lease_until is decoded only if started_at is NULL. SQLx 0.8.6 binary
chrono decoding can panic on infinity (chrono 0.4.45 NaiveDateTime +
TimeDelta overflow), while C returns controlled 500 with no mutation.
Other finite dates beyond canonical years 1..9999 hold501 if decoded;
unused fields on terminal or already-started receipts are not filtered.

Actual hardened serial suite exit0: six malformed full-DTO precedence
cases (Rust 422, C501 held), eight historical depth/range decode errors
(never-started repair and terminal rows, Rust/C500 exact with full rows
unchanged), four valid bounded response rows (including depth127 and
integer extremes), NULL replay and three oversized/ambiguous holds.
Four explicit infinity scenarios verified original panic log and connection
closure vs controlled C500, all unchanged; three ignored timestamp cases
confirmed exact successful original/C response and subsequent healthy
router use. One out-of-range finite timestamp held501. Full prior typed
suite and fixed no-batch/explicit-batch fixture regression passed serially
on same final build (one disposable PG at a time). No live HTTP route.
