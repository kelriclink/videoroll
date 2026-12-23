# P2 state read (native extension; outside the 217 legacy route catalog)

Source first: `rust/src/bili_p2.rs` AppendRecord, LOOKUP, get, router,
resolve; `legacy_contracts.rs` TASK_VIEW/read_visible_task/core_router,
`api.rs` authorize/legacy_protected; historical_p2_append.rs execution
evidence and public id handling; migrations 20261122000017, 20261123000027,
20261125000041; original p2_isolated.sh and historical_p2_append_isolated.py
read assertions; frontend api/publish.ts append call and task_read.c existing
summary projection. The original read uses historical public dubbing UUID,
not the media recovery ledger id, and accepts visible Python-owned tasks.

The protected GET /tasks/{id}/publish_jobs/{publish_job_id}/p2 returns the
exact 16-field typed AppendRecord (no raw request/result object), nulls,
Chrono UTC 0/3/6 digit timestamps and public historical id. Invalid path
UUID and auth ordering match original. The bounded off-loop read uses
READ ONLY PostgreSQL transaction, 5s per statement and SQL-side 2MiB cap,
with one row snapshot for the DTO and historical id. No mutation, external
calls, credential, file, or process access. POST resolve is deliberately
held: unknown-state release and owner archive proof are consequential;
HEAD/method handling and raw encoded slash/dot path admission are also
not qualified. This is a partial native extension; no legacy route count
or production ingress changes.

Actual private no-network PG18 fixture: pre-edit 21 Rust responses vs C404,
post-edit 26 exact read cases including 7 states, nulls, all fractional UTC
forms, upper/simple/braced/URN UUIDs, unauth before malformed path,
different/missing task/append, true query, encoded question/hash,
historical Python-owned public id, missing/invalid historical id (500), and
historical state without native jobs. Snapshots unchanged. Rust API strace
asserts one exec and no successful external connect.

```sh
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/bilibili_p2_read_differential.py --fixture-netns'
```
