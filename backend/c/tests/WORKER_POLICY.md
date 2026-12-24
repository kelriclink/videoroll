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
