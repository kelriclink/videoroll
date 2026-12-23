# Test-only two-SAU native mixed admission qualification

Source first: social_publish.rs mixed_enabled/admit_batch/mixed_receipt,
PublishAllRequest, batch_platforms, shared_media_root and asset_key,
publish_review.rs ensure_approved/review/fingerprint, sau_publish_native_v1
normalize_meta, storage::verify_original_read/task_asset_key, native
SAU account/login validation and sau_worker_native_v1::enqueue (outbox/inbox
only), original batch/task/account/asset/outbox/inbox schemas and previous
mixed_publish_isolated.py. Original manual positive mixed code has a local
ffprobe invocation. No worker is run by admission.

Bilibili-plus-SAU is **held**: prepare_mixed requires Bilibili credential
decoding and fingerprints serialized ArchiveMeta, whereas SAU normalizes
to only title/desc/tags. The single current review fingerprint cannot
simultaneously equal both shapes; a model call would be needed (unless
review disabled). Do not claim this test proves Bilibili+SAU mixed positive
admission. Instead native mixed opt-in admits SAU-only Xiaohongshu and
Kuaishou. Both normalize the exact same fixture metadata, both can reuse
one existing synthetic approved fingerprint, and account validation is
local original DB (no standalone account_checked HTTP).

The C driver is EXCLUDE_FROM_ALL, not a runtime handler or installed service.
Requires an isolated interface namespace with only loopback, owner-only
/tmp/vr-sau-mixed-* directory, exact synthetic Unix-socket database URL
and random marker stored in private test DB. Fixed account IDs/name with
**empty secret**, known exact approved fingerprint, rules, synthetic v2
file bytes/asset size/hash/live row, no subtitle, no credential read,
provider/model/publisher/worker/process call. Existing replay uses actual
C guard. New admission is possible solely inside this test-only fixture;
actual runtime POST still holds501 for new admission.

Original Rust API uses a fixed fixture-only C ffprobe executable that
accepts exactly the expected argv, root/canonical UUID and known synthetic
file bytes followed by EOF; no shell or network. Private
PG18 is Docker --network none with bind-mounted Unix socket, trace asserts
only API+fixed probe execs and PG Unix connections (failed NSS absence
allowed). C driver trace asserts one executable and only PG connections.

```sh
cmake --build backend/c/.deps/cmake-debug --target videoroll-c vr_sau_mixed_admission_driver vr_sau_mixed_fixture_probe -j1
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/sau_mixed_admission_fixture.py --fixture-netns'
```

Actual final suite exit0: original and C-first each exact normalized task,
batch/fingerprint/expected targets, two submitting publish_jobs, two
native_pending outboxes and pending original inboxes, null leases,
zero attempts, no workflows, same asset/ref/storage and approved review
untouched; independently verify 7-day default inbox reference deadline,
normalize random IDs and wall clock only. Existing replay via Rust API,
C API and fixture driver returns same receipt; six concurrent mixed
admissions persist exactly one two-target batch, no duplicate dispatches.
License, canceled task, missing live asset, occupied history, active
workflow, invalid second account and pending login exact refusal,
immediate second-outbox insert failure and deferred commit failure
rollback all rows and recover. Unapproved or nonmatching exact fixture
media C-only held501 (do not invoke original model/probe branch).
No production or real platform modified; no catalog change.


Independent review remediation (actual full fixture exit0): reject every
ambient PG* environment entry before opening libpq; fd-relative no-follow
root/pg directory and exact .s.PGSQL.5432 Unix socket check. Negative
PGHOSTADDR, PGPORT, PGSERVICE, symlink pg directory, absent socket,
symlink socket all returned2 with zero connect syscalls. Trace matches
the exact disposable root socket path, not merely a PostgreSQL suffix.
Probe is an EXCLUDE_FROM_ALL C fixture copied into private root, with
canonical lower-case UUID path, strict argv, no-follow root/subdirs/file,
regular exact size and complete bytes plus EOF. Text/extra newline/NUL
suffix, wrong filename/root, uppercase/traversal path and symlink
rejected. All prior original/C positive, concurrency, refusal and
rollback assertions passed. No production or runtime route changes.
