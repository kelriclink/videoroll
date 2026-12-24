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

Scope: canonical path xiaohongshu/kuaishou/douyin, native-only no batch and existing explicit batch, actual
task/account IDs, media reference defaults/storage/s3 and optional cover,
actual metadata title/desc/tag normalization and platform_options. Typed
UUID uses shared UUID parser/formatter, storage key uses shared UTF-8
normal-component validator. Metadata trims Unicode whitespace using
existing helper and folds ASCII tags exactly, supports signed/unsigned
integer text and comma/fullwidth-comma tag lists. Nested options retain
integer Value and object/array shapes. Raw numbers are inspected before
conversion; float/exponent/negative zero, out-of-range, duplicate JSON
members, embedded NUL, depth >64, oversized request or non-ASCII tag
folding are conservatively held 501. Noncanonical
path aliases, unsupported typed/extractor shapes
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
task update only without explicit batch and if not published, original receipt response, commit.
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


## Existing explicit batch extension
Original task eligibility precedes the task-owned batch lock. The complete
expected_targets JSONB is checked for bounded serde Value decode before
validation of every target key and membership. Exact original platform,
nonempty account byte identity (otherwise default), optional matching string
key and deduplication are preserved; 1..64 targets. Excess key length
(512 bytes) and ambiguous JSON numeric/size values are held 501 before mutation.
Prior existing batch receipt takes priority over other active receipts;
mixed ownership prevents rebind but permits exact replay. Submitted/published
copies retain original raw SQL metadata merge and receipt columns, do not
dispatch anew. Unbound active receipts can rebind; other unresolved batch
conflicts. Rebind/copy ordering precedes chrono and response guard. Explicit
batch admission never changes task/batch state, never reconciles batch or
calls worker; no creation, no raw HTTP route. The existing typed no-batch
guard and fixed fixture continue to be required regression suites.

New differential test: sau_direct_typed_batch_differential.py --fixture-netns
under the same isolated router/PG and strace guards above. Three actual
new/replay pairs, including 64-target boundary and different platform;
9 malformed/mismatched lists, foreign batch, mismatched account, JSON
null and three definitely invalid numeric/depth values compared original
and C status/body with complete rows unchanged. Four bounded target
holds (two ambiguous numbers and two size/key budgets).
Seven historical success pairs (copy/rebind/repair/opaque deep and
overflowing metadata, plus exact mixed receipt), exact-prior priority,
and eight historical refusal/rollback pairs, plus mixed chrono precedence.
Cross-engine six-way duplicate admission, competing batches and two
accounts; outbox and deferred inbox failure for both new and historical
repair, and publish_jobs copy/rebind trigger failures. Full normalized
task/batch/job/event/inbox/asset row comparisons and stable replay.
The fixture schema declares expected_targets NOT NULL; SQL NULL guard is
defensive and not exercised. Exact equal created_at/id tie ordering uses
the original ORDER BY CASE,created_at DESC,id DESC; separate tie fixture
not run. No live service or worker verification.


## Canonical Douyin extension
Original Rust normalize_meta: LF-delimited author prefixes, per-line Unicode
trim, repeated 熟肉 prefix removal with empty fallback after initial required
title validation, six ordered separator suffix candidates with UTF-8 boundary
check, original author-only description truncated at 1000 Unicode scalar values
then trimmed, case-insensitive videoroll removal and four-tag limit. This
canonical core permits exact equal UTF-8 suffix bytes and ASCII-only
candidate/author case comparison. Otherwise a differing Unicode candidate
whose separator and valid byte boundary could permit lowercasing equality
returns 501 without admission; no Unicode version parity claim. Non-ASCII
tags and unsupported typed request shapes remain held; original raw-path
aliases remain excluded. All task/account/batch admission guards, historical
receipt decode, enqueue repair, rollback and ownership are unchanged.
Use sau_direct_typed_douyin_differential.py --fixture-netns with the same
private native-only Rust router/PG marker and trace guards. No actual browser,
platform worker, publication, HTTP registration or real credentials.


Actual isolated canonical Douyin differential and all three prior typed-batch,
typed no-batch, and fixed driver suites passed serially on the final compiled
C driver. New fixture checks 20 successful new/replay pairs (full normalized
rows and exact metadata, including batch and published task preservation),
14 exact no-write semantic refusals, two unsupported Unicode no-write holds,
three historical full-row copy/rebind/repair comparisons, six simultaneous
cross-engine callers, and four immediate/deferred transaction rollback cases.
Private PG and native-only router cleaned after each suite; no live route.
