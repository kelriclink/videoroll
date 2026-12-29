# Native publish cleanup consumer

`vr_outbox_publish_cleanup()` handles exactly `rust.publish.cleanup` on
the original PostgreSQL outbox. It is inactive unless
`VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`. `videoroll-c publish-cleanup-worker`
starts immediately and then ticks every five seconds (skipping missed slots);
`videoroll-c publish-cleanup-tick` reads one page and exits. Each page contains
at most 32 due rows with canonical batch/task identity, in index order. The
resident keeps a process-local cursor and time cutoff until the scan wraps. It
moves past failed rows and consults the same durable events on a later pass.
SIGINT/SIGTERM stop new work between events. Neither command dispatches other
Outbox event kinds. Do not start the C role until the Rust owner of this event
kind is stopped and drained; no deployment or supervisor change is included.

- The task, batch and event are locked in the existing order; an existing
  completed `rust-publish-batch` receipt acknowledges a duplicate without
  adding an attempt or replaying writes. An incompatible receipt is deferred.
- The current batch set is computed per platform/account across the task’s
  history. All current batches must have succeeded and their newest finish
  must be at least 24 hours old. Existing task, workflow, media, and
  unresolved-publication guards still apply.
- Only references for this task or its terminal workflows are released. Keep
  protected assets, another task’s assets or subtitles and the newest raw
  object when there is no final asset. Another owner’s references are never
  removed by this consumer, even when the object is shared. The release count
  is the number of distinct objects changed, not the number of rows deleted.
- Each released object stays registered and live; its retention is extended
  to at least one hour and never shortened below a manual hold. Native workdir
  rows are inserted or extended without resetting an older workflow binding.
  Batch marker, receipt, and ACK commit with all of these changes. No paths are
  opened or unlinked and no task, asset, subtitle, or storage-object row is
  deleted. Physical GC remains a separate responsibility.

Some cases intentionally stay deferred or retained rather than taking over
unclear state: malformed historical targets, inaccessible aggregate identity,
unconfirmed prior delivery metadata, incomplete/leased/future-dated receipts,
unknown `v2` namespaces, and unverified original-layout provenance. The write
path holds at most 1,025 candidate object locks, deferring (without writing any
cleanup effects) if more than 1,024 candidates are discovered. Retained
unknown keys and oversized jobs require reconciliation; this consumer does
not grant new GC authority for them.

The caller should count delivery only for `true` with `acknowledged=true`. A
failed commit may mean its acknowledgement was lost. Inspect the same durable
event and operation key; retry only through the ordinary selector, never by
creating a replacement event or replaying reference/retention effects directly.

Run the offline regression fixture from the checkout root:

```sh
env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C \
  python3 -Bu backend/c/tests/outbox_publish_cleanup_isolated.py
```

After a full C build, exercise the real resident entry separately:

```sh
parent=$(readlink /proc/self/ns/net)
unshare -mn --propagation private python3 -B backend/c/tests/outbox_publish_cleanup_resident.py \
  --parent-netns "$parent" --c /path/to/videoroll-c
```

It runs two C consumers concurrently to check replay, inserts a second event
with the same operation key, and injects both a failing ACK statement and a
deferred trigger that rejects COMMIT. The test compares durable snapshots and
checks reference counts, retention, workdir bindings, and prerequisites. It
uses the canonical migrations, a cached PostgreSQL/pgvector container with
network disabled, and its private Unix socket; it does not start either app.
