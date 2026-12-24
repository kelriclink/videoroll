# Local recovery-run digest I/O deferral

Original chain reviewed: Rust `executor::execute(Download)` invokes
`ingest::download_youtube`, which validates the current task-owned
`SourceRecovery` proof, creates the generation directory, and uses
`storage::AssetRegistry::sha256` for both restored registered source
and finished staged media before registration/settlement. That Rust
function opens the verified path and reads the full file; `read(...)?`
propagates the original `AppError::Io` (OS errno). The local-only
`executor::worker_loop_inner` drops its stage guards, chooses pause first,
then uses `infrastructure_reason` (actual ENOSPC only) to invoke
`scheduler::defer_claim`; no arbitrary error can refund an attempt.
Original defer fences running job token/generation/stage/workflow/task
ownership, clears lease, refunds the attempt, delays 60s, writes the
canonical reason/event and records the queue failure sample. The
existing C typed policy and locked SQL already implement this boundary
for ordinary download.

The explicit C `download-recovery-run` now remembers only the raw
ENOSPC from `vr_storage_fd_sha256_controlled`'s digest `pread`, using
`vr_error_set_io`. The SHA helper's pause/heartbeat callbacks return
untyped errors and do not preserve an OS errno; text, ffprobe, metadata,
transfer, setup, linking, other I/O and checkpoint-only errors are NOT
promoted. After closing file descriptors, rolling back transaction,
freeing buffers and checking pause (which still wins), it invokes the
reviewed `vr_download_worker_defer_io` only for an already claimed
explicit transfer-capable worker with no remote renderer or gateway.
That adapter uses the actual OS errno, then the existing fenced
transaction. No SQL, HTTP route status, production dispatch or schema
changed. This qualifies one real failure branch, not a full recovery
worker or general I/O parity.

`download_recovery_hash_io_differential.py` uses fresh disposable local
PG and synthetic local media. Targeted LD_PRELOAD read/pread fault only
fires for the exact hashed fixture file in the tested worker executable,
not ffprobe or other children. It verifies Rust/C restored source and
staged source ENOSPC on the final allowed attempt (still refunds, pending,
60s, exact event/sample, original asset/receipt and file untouched).
Negative cases verify that unqualified C EIO/EACCES, checkpoint-only,
remote/gateway conditions stay fail-closed; test gates pause/expired
lease during actual read; fake child disk text is a normal failure, not
an infrastructure refund. No genuine external service, downloader
network, platform or production database invoked. Existing source
recovery and ordinary IO regression scripts also exercise related
scope and fault paths; only exact completed runs count as evidence.

Build: full Debug backend + SHA/progress target passed.
Targeted evidence: test run wc_job_16jeti5BIb4Ni3Ib printed PASS for both
actual paired cases, five held C cases (EIO/EACCES, checkpoint-only,
remote renderer, worker gateway), pause and expired-lease races, and
actual paired misleading child diagnostic. Independent held cases expire
only their verified disposable test lease before testing the next case;
otherwise two held leases can exhaust the original concurrent admission
budget. Earlier fixture run failed for that reason, not a C logic mismatch.
