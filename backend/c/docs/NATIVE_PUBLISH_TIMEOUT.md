# Publishing timeout role

`videoroll-c publish-timeout-worker` explicitly selects the C equivalent of the
Rust Worker publishing timeout timer. It runs immediately and then on monotonic
60-second slots, skipping accumulated missed periods. `publish-timeout-tick`
runs one page and exits. Neither command is started by the API, maintenance,
or a native-only feature flag. `PUBLISHING_TASK_TIMEOUT_HOURS` defaults to 48
and clamps valid integers to 1–87,600. The resident process reads it once.

After the operator stops and drains the Rust timer and any manual scanners, use
one selected owner. This changes neither deployment nor notification/cleanup
ownership. The original `videoroll:v2:publish-timeout-scan` advisory lock gates
the scan on a dedicated session to the same database; it is defense in depth,
not a substitute for the ownership handoff. This session has a 5-second SQL
statement timeout. Connections and an in-flight transaction can delay shutdown.

Each tick reads at most 100 tasks in `(updated_at, id)` order with a process-local
cursor. Only stale, Rust-owned tasks proven quiescent can change. Ambiguous
standalone publication remains unknown and requires platform verification,
not a replacement publication. A proven native batch reuses the normal
reducer and its idempotent completion/retention event keys; terminal batches
can settle only the matching waiting parent. Nothing calls a platform, retries
an upload, or creates `publish.dispatch`. The publication fence is also exposed
for future restart integration; this role does not modify restart endpoints.

Live task/ledger locks or unproven evidence defer a task. Only a confirmed
transaction counts as recovered; failed/uncertain transactions are not replayed
within the tick. `SIGTERM`/`SIGINT` stops before the next task transaction, not
in the middle of the current one. One-shot exits 1 for scan or task transaction
errors; gate contention and deliberate deferrals are successful no-ops.

Use the socket-only `publish_timeout_isolated.py` and `publish_timeout_resident.py`
fixtures with the cached PG18 image, never a production DB.
