# Native worker policy (dormant)
Original source: `rust/src/executor.rs::infrastructure_reason`,
`worker_loop_inner` (dispatch, 5s pause poll, 30s heartbeat, stage drop,
subtitle trace interrupt, settle/defer/fail), `rust/src/domain.rs::Stage`,
`rust/src/error.rs::AppError`, `rust/src/asr_broker.rs::ADMISSION_EXPIRED`,
and `rust/src/scheduler.rs::{suspend_claim,defer_claim}`.
The scheduler deferral uses exact job token / task / workflow / generation /
stage / running ownership and expiry; locks task then workflow; only
infrastructure defers serialize queue pause/advisory gate; decrements
attempt once, releases lease, delays infrastructure by 60s, emits the exact
event and mirror transition, records queue failure except GPU not ready.
The existing dormant C subtitle-specific DB settlement primitive stays
unchanged. This patch is only the pure classifier and interruptibility rule,
not a new scheduler caller.

The typed fault discriminant preserves original Unavailable/Conflict/
Upstream (connect or timeout evidence)/Io (original errno) distinctions.
Messages are explicit byte spans rather than NUL-terminated strings;
exact, prefix, and substring comparisons mirror Rust, including embedded
NUL, case and whitespace. Do not infer transport flags, errno, or type
from flattened status codes, strings or arbitrary failures. Publish/cleanup
never classify or interrupt; remote renderer/gateway disables interruption.
Caller still must release process/HTTP guards and handle trace, verify lease,
and choose appropriate settlement, not classify a generic error by text.

Run `python3 backend/c/tests/worker_policy_oracle.py` from the repository.
The test compiles the actual C port with strict warnings and extracts the
original Rust function and exact local interruption expression directly.
Typed synthetic error stubs expose only the needed variants and reqwest
predicate booleans; actual IO errno comes from std::io. Matrix covers all
six stages, five fault categories, remote/gateway flags, 35 message
variants, transport booleans and absent/ENOSPC/EIO. It checks exact reason
and interruptibility for every row, including intentional Rust substring
semantics (e.g. HTTP 5030 matches HTTP 503).
22,680 comparisons passed on the isolated worktree. This is not an actual
reqwest predicate mapping, HTTP, DB, worker-loop, timer, cancellation or
production end-to-end test. No route status, schema, production runtime,
provider, platform or external network changes.

## Typed download I/O settlement adapter

Follow-up qualification: original `executor::worker_loop_inner` defers
known infrastructure only after dropping stage guards, after pause and
before ordinary failure; `infrastructure_reason` uses actual
`AppError::Io` OS errno. Original `scheduler::defer_claim` checks running
lease/task/workflow/stage/generation and local ownership, clears native
lease, refunds one attempt, delays 60s, writes original reason and event
and records the queue failure. The C `download_worker_settle` implements
the existing scoped SQL transaction with exact locked lease and canonical
allow-listed reasons. No SQL is changed by this adapter.

The C `ordinary_download` already checks `original.system_errno==ENOSPC`
after releasing the file/transaction guards and after pause and its
migration-only unsupported-scope branch. It now routes that exact
branch through `vr_download_worker_defer_io`, which accepts only a
`vr_error` carrying an actual syscall errno and uses the typed
`vr_worker_infrastructure_reason` before calling the prior SQL
settlement. `vr_error_set` clears errno; `vr_error_set_io` preserves the
syscall-origin value. Unknown I/O remains ordinary failure/recovery
according to the existing branch. No other call site is wired; in
particular historical recovery and synchronous HTTP manual download
remain unchanged. No flattened diagnostic/status is upgraded into
transport evidence.

`worker_defer_io_oracle.py` compiles the actual adapter extracted from
worker_failure.c with real error.c and worker_policy.c, strict C17 flags
and a fake settlement. 756 combinations of error kinds, six messages,
absent/non-ENOSPC/ENOSPC errno and successful/failed SQL delegate
results passed, plus five clear/null guards. The test also verifies the
single call site and preserved pause/scope/ENOSPC order. This proves
only adapter selection and result propagation, not DB behavior.
Existing 22,680-case classifier oracle and strict syntax-only compile
of both changed C translation units passed. Final integration should
rerun `download_ordinary_io_differential.py` with disposable PG and
synthetic local fault injection (covers ENOSPC mkdir/read, EACCES/EIO
ordinary failure, and misleading downloader text). No production
process, database, network, media source or route state was touched.
