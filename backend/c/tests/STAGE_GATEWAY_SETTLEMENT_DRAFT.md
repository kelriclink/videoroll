# B202 ordinary gateway settlement source draft

Depends on exact B196. Rust `api.rs::ExternalCompleted / external_completed`,
`executor.rs::remote`, `domain.rs::StageOutcome::result_payload`,
`scheduler.rs::complete_external / transition / settle_locked / insert_job`,
`task_manual.rs::auto_platform_selection`, `media/dubbing.rs::dubbing_enabled
/ echo_selected`, and `dubbing_handoff::MODE`. C native Subtitle reuse and
remote-render specialized settlement remain independent.

Only exact simple nonparallel Subtitle/Dubbing. Outbound B196 retains private
verified wire frame and exact original leased request; immediate completed
(default result {}, including null) or skipped (reason/default) builds typed
result wrapper with recursive Value last-wins. B209: the mutable skipped
object must be serialized/reparsed before copying its immutable root
(`vr_json_root_value` returns NULL for mutable documents); preserve exact
custom/default reason object, never substitute JSON null. Then transaction with exact
parent/workflow/job lock, immutable original payload/current lease.
Accepted ticket remains B196 awaiting. Distinct callback owner binds exact
DB, WorkItem and raw authenticated frame/ticket; owner unminted/hard false,
atomic one-use, no public receipt injection. Callback requires original typed
ticket and mandatory arbitrary result Value, wrapper duplicates rejected,
native-batch prefix and Publish excluded. Ticket-identical succeeded result
replay read-only before running parent fence; different result/ticket holds.
Awaiting callback parent current generation/stage and exact ticket/lease-null.

Normal Subtitle updates matched optional compat row, status/progress,
error/lease/heartbeat clear, exact projected request_json/artifacts
and no_speech_detected; Dubbing rejects remote dub_burn_in receipt/execution.
Original configuration and effective profile typed gate holds existing
parallel/Index-Echo/postpub/special branches and the first Subtitle branch
that would dynamically create parallel YouDub. No fake simple progression
through unsupported branches. Ordinary completion writes exact job result,
job.succeeded event, canonical next inbox Render max_attempts 5 or Publish
max_attempts 1 and current stage; it does NOT execute next or mark task
published. Next job conflict is allowed only when exact equivalent pending
unclaimed row exists; strict affected/readbacks before commit, including
exact unchanged WorkItem DTO and external ticket, next pristine result/ticket/lease and exact
optional compat row or absence after all subsequent mutations. Once any
settlement write is attempted, a failed query/affected check or void rollback
cannot establish known no-effect: explicit SETTLE_UNKNOWN. Unknown commit
also stays unknown, no auto replay. Outbound exact request and response
retained on ambiguous settlement; callback owner/frame/ticket must be retained
until independently reconciled. Read-only identical replay unchanged.

Source only, not compiled/tested. No live DB/callback/HTTP/credentials,
no raw route, no new alias, no provider or production changes. Stronger
holds: unsupported config/deep/malformed JSON/chrono, raw ingress/auth owner,
dynamic profile changes by noncompliant writers, exact sidecar malformed
request projection, full publish/parallel/remote P2 settlement, retry and
callback duplicate semantics under exceptional circumstances. Future isolated
actual HTTP/DB differential required for ordinary completed/skipped/default
result, malformed/duplicate/typed carrier, exact replay and different ticket
or result, canceled parent, stale generation/lease, optional compat row and
no-speech, dynamic parallel holds, P2 and Publish holds, affected suppression,
existing next operation, rollback and unknown COMMIT. No tests in source wave.
