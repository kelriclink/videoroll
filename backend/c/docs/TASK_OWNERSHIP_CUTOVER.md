# Offline historical task ownership cutover

The C CLI uses the shared PostgreSQL ledger: a historical task is stored with
`tasks.runtime_owner='python'`; successful adoption transfers that original row
to `'rust'` (the shared native owner, including C). There is no literal `legacy`
owner in the schema. Existing task, asset, external run and publication IDs are
preserved. A completed `rust-task-cutover` inbox receipt records the transfer;
a repeat single-task request returns the receipt without scheduling more work.
An already-native task without such a receipt is not treated as adopted.

## Commands

```sh
videoroll-c task-ownership-audit [--after UUID] [--limit N]
videoroll-c task-ownership-bulk [--after UUID] [--limit N]
videoroll-c task-ownership-bulk [--after UUID] [--limit N] --apply --quiesced --plan-token TOKEN
videoroll-c task-ownership-adopt --task UUID --quiesced [--resume] [--stopped-run UUID]...
```

- **Audit** is unchanged. It is a read-only repeatable-read inventory, sorted
  by UUID, with a default limit of 100 clamped to 1–1000. A `resume_candidate`
  is a database-only hint, not a guarantee of file validity or approval to apply.
- **Bulk plan** also runs read-only. A page of 1–500 rows (default 200) is
  classified as `safe_terminal`, `resume_candidate`, `manual_review`, or
  `requires_reconciliation`. It starts with the same blocker checks as audit
  and adds bulk checks for task leases, pending downloads, conflicting cutover
  receipts, and terminal `published` tasks without confirmed external receipts.
  Bulk only writes safe `failed`, `canceled`, and receipt-backed `published`
  tasks. It never creates a workflow. Apply recomputes the exact reviewed page
  under locks; repeat the same `--after` and `--limit` as planning. A changed
  page rejects the token with no task writes. The SHA-256 token binds the page,
  including its classifications and cursor, not the entire database and not an
  authorization secret. To continue use the reviewed page's `next_after` and
  plan a new page; do not replay an applied token expecting the same page.
- **Single adopt** rechecks the shared blockers under lock. Externally stopped
  Hatchet runs can be retired only when the supplied IDs exactly match the
  active Hatchet run set; IDs are preserved and state becomes `superseded`.
  Without `--resume`, a successful transfer does not start any work. Untouched
  pending Python downloads require explicit download resume. With `--resume`,
  publication history, unknown source license and unsupported checkpoints are
  refused. The newest required raw video and render SRT (plus applicable
  optional subtitle assets) are checked under the configured storage root;
  inconsistent final/raw assets, missing files, invalid video/SRT, and recorded
  size or digest mismatches block resume. C uses the existing pinned-file
  storage/ffprobe helpers (no symlinks; local MOV/MP4 or Matroska/WebM video
  families). Other historical containers require manual reconciliation.
  The native workflow and its one
  initial job are committed with the ownership receipt, with auto-publish and
  auto-dub-P2 disabled. No worker or provider is called by the CLI.

Both write paths require `VIDEOROLL_V2_C_TASK_OWNERSHIP_ADOPT=true` (default
closed), `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`, and `--quiesced`. They load the
normal C configuration (`DATABASE_URL`, `VIDEOROLL_V2_STORAGE_ROOT`, and
`VIDEOROLL_V2_INTERNAL_TOKEN`, plus optional `VIDEOROLL_V2_FFPROBE`). Bulk apply
also requires `VIDEOROLL_V2_STANDALONE=true`, no compatibility producers, a
complete verified SQLx migration ledger and compatible DB collation. It never
runs migrations. The operator must really stop old and new producers/consumers
before confirming quiescence; the CLI cannot confirm external stoppage for
itself. Contending writers cause fast failure via `SHARE ROW EXCLUSIVE NOWAIT`
locks; re-inventory before retrying. The task and receipt updates are atomic.

## Outbox boundary

Task adoption transfers task ownership, not delivery-event ownership. In-flight
outbox effects, render, subtitle, dubbing, publishing and inbox evidence can
block adoption. As in Rust, certain untouched and deduplicated historical batch
cleanup/finished events do not by themselves block the task transfer. This CLI
never rewrites `outbox_events`. Use `outbox-audit` and the independently gated
`outbox-adopt` command for event cutover; that command checks task ownership and
validates its own event shape and delivery evidence. Do not resume workers
while unresolved delivery evidence is still being reviewed.

## Offline acceptance

```sh
sh backend/c/tools/build-backend.sh
python3 -B backend/c/tests/task_ownership_cutover.py --c backend/c/.deps/cmake-backend/videoroll-c
```

The fixture boots a disposable cached `pgvector/pgvector:pg18` Docker image
with no network or published port, applies the repository schema, and uses only
its private Unix socket. It requires `unshare`, `ip`, Docker and `ffmpeg`.
Add `--rust /path/to/videoroll-v2` to compare the complete bulk plan and token
against the Rust CLI on the same data.
It checks read-only pagination and selection rules, migration guard, stale
plan refusal, NOWAIT contention, rollback on blockers, shared receipts, and all
three recovery checkpoints with local synthetic media. No production workers,
provider calls, or real historical tasks are used.
