# Original SAU intent + mixed-native state read extensions (partial)

Source first: Rust social_publish.rs SocialIntent, PROJECTION, visible,
NATIVE_SOCIAL_VIEW, list/get/router, legacy_contracts::read_visible_task,
api::authorize/legacy route layer, operation inbox migration 20261123000028
and predecessor 20261122000018, original publish_batches/publish_jobs
schema, rust/tests/mixed_publish_isolated.py history list/detail
assertions. Current origin/main ea3c9a0 had no matching C routes; these
native extensions are separate from 217 legacy catalog and existing
task publish_jobs summary. No frontend call path change.

GET /tasks/{id}/social_publish_jobs and /tasks/{id}/social_publish_jobs/{job_id}
use existing orchestrator protection. Visible historical task (including
Python ownership) accepted as original. All legacy intent states, account
and sidecar IDs, attempt and nullable external fields exact; native mixed
batch rows include batch_id, attempt 1, sidecar ID equal job ID, and only
submitted with text receipt_verified=false plus empty/null external id
and URL projects unknown. Original old rows first, created_at descending
(no tie-break specified by Rust); native rows created_at/id descending;
100 overall cap. Detail prefers native mixed job if both share ID.
No metadata, options, error, private response content, credential, or
inbox/outbox payload returned. Both variants response is always null;
native only reads receipt_verified text for that state mapping.
Corrupt required legacy typed fields conservatively match original500.

Bounded off-loop READ ONLY transaction, 5s statement timeout, two MiB
projection budget before transfer. Oversized visible string rows skipped
for JSON construction and entire response held501, aggregate budget
checked before JSON aggregation. No write, no filesystem/network/model
or worker command. Raw slash/dot ingress, HEAD/method and extreme
database DTO corruption beyond tested fields remain held; partial native
extension, no legacy counter change, no production cutover.

Actual isolated PG18 netns paired:
```sh
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/social_publish_read_differential.py --fixture-netns'
```

Original pre-edit 38 cases; final actual 46 paired including old seven
states, new mixed confirmation/unknown, redaction, native detail collision,
historical Python-owned populated task, old priority and 100 cap, native
timestamp/id tie, old-only cap, malformed/alternate UUIDs, auth before path,
true query, encoded hash/question, 404 details, corrupted legacy fields,
2.1MiB hidden response redacted. Oversized visible detail/list and combined
aggregate held501, snapshots unchanged. DB lock produces bounded C500,
health remains responsive below 1.5s, exact reads recover. Actual Rust
API strace asserts one executable and only private DB connect. Debug
C17 build, 217 route audit and progress regression passed.
