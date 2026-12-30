# Explicit database worker supervision

`videoroll-c worker-group ROLE [ROLE ...]` is a separate, opt-in foreground
command for the Linux backend-libraries build. It is **not** the Rust Worker,
an API startup hook, a cutover, or a production deployment change. It never
starts a default set. Before enabling it, stop and drain the Rust owners,
standalone C residents and manual ticks for **each** selected responsibility.
Ensure a single supervisor owns them. This command checks one argument list,
not other processes, machines, database leases or deployment ownership.

Set `VIDEOROLL_C_ENABLE_WORKER_GROUP=true` exactly, in addition to normal
worker configuration and the selected roles' own flags. For example, after
that handoff, the following selects two schedules and nothing else:

```sh
VIDEOROLL_C_ENABLE_WORKER_GROUP=true videoroll-c worker-group worker-maintenance auth-login-limit-gc
```

## Accepted roles

| Exact name | Existing schedule | Responsibility and additional gate |
| --- | --- | --- |
| `worker-maintenance` | 60 s | Subtitle lease requeue, paused media, exhausted jobs, translation traces |
| `worker-maintenance-with-reboot-recovery` | startup + 60 s | **Alone only.** Same four stages; attempts previous-boot recovery once on first usable connection in local topology only |
| `auth-login-limit-gc` | 300 s | Expired login buckets only |
| `storage-retention-worker` | 300 s | Terminal/published resource retention decisions, not physical deletion |
| `publish-timeout-worker` | 60 s | Standalone publication timeout reconciliation |
| `publish-cleanup-worker` | 5 s | `rust.publish.cleanup` only; `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true` |
| `publish-batch-finished-worker` | 5 s | `rust.publish.batch_finished` only; `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true` |
| `social-reconcile-worker` | 15 s | Stale SAU handoffs and receipts; `VIDEOROLL_V2_ENABLE_SAU_PUBLISH=true` |
| `bili-p2-reconcile-worker` | 15 s | Stale P2 intents and subtitle extension; `VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true` |

Both maintenance variants own the same recurring work. Recovery is exclusive
even with otherwise independent roles: there is no completion barrier or
success guarantee for the startup attempt. It does not perform general GC,
publication, scanning or media execution. The two outbox residents have
separate event predicates and cursors; neither reconciliation role consumes
these events. These roles can still contend for common database rows.

The parent checks the entire list and explicit feature gates before forking.
No duplicate, option, alias, path, tick, API, service or nested group is valid.
Residents that launch tools or child ticks, filesystem sweeps and scanners
are deliberately outside this leaf-only allow-list. Each selected command is
started once, with its original environment, independent timer, missed-tick
behavior, setup retries, cursor, business validation and exit policy intact.
Starting several roles is **not atomic**: a role can run before another fails
configuration or setup. There is no readiness signal or per-tick watchdog.

## Exit and recovery

Use an ordinary unprivileged binary (no setuid/setgid or file capabilities),
Linux with `close_range`, and `/proc` mounted. The children arm `SIGKILL` on
parent death, verify parent identity, close descriptors above stderr and
execute `/proc/self/exe` with exactly the selected literal command. There is
no executable override, shell or PATH lookup. Only direct children are
supervised; adding a resident that launches subprocesses needs a separate
descendant-lifetime design.

`SIGTERM`, `SIGINT`, `SIGHUP` and `SIGQUIT` stop the group (no reload).
Any unexpected resident exit, even status zero, or a spawn failure also stops
the group. The parent sends `SIGTERM` to all outstanding children and reaps
them under **one** five-second monotonic grace period. On timeout it sends
`SIGKILL` and waits up to one additional second; incomplete reaping is an
error (e.g. uninterruptible kernel I/O). No automatic respawn or replay.

- `0`: requested stop with clean child exits.
- `2`: disabled group, invalid selection or missing explicit role gate.
- `1`: supervision/start failure, unexpected exit, failed child shutdown or
  forced termination. Check durable state before any restart: an in-flight
  SQL operation may still complete and a lost acknowledgement does not prove
  rollback. Do not configure blind supervisor retries.

## Offline verification

From `backend/c` run:

```sh
env -i PATH=/usr/bin:/bin LC_ALL=C python3 -B tests/worker_group/test_worker_group.py
```

The test compiles only the supervisor and a standalone C stub in a private
directory in `/tmp`. It checks pre-fork rejections, exact selections,
inherited descriptors and signals, a stop pending before the first fork,
partial startup, normal and abnormal exits, a shared kill deadline
and abrupt parent death using a local subreaper. No database, worker code,
network access, configuration file or production credentials are needed.

To test the built CLI as well, use a short, Docker-visible `TMPDIR` outside
the checkout and the cached `pgvector/pgvector:pg18` image. From `backend/c`:

```sh
TMPDIR=/opt/videoroll unshare -n python3 -B tests/worker_group/isolated.py \
  --parent-netns "$(readlink /proc/self/ns/net)" --c "$BUILD/videoroll-c"
```

This uses a disposable migrated database, verifies that only the two selected
roles perform their respective maintenance and checks a clean group shutdown.
