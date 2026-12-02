# Native YouDub phase scheduling

The scheduler preserves the existing workflow/job lease, source identity pin and
persistent SQLite stage receipts. With two dubbing job slots it admits at most
one long job (duration > 30 min by default, or unavailable duration). Short jobs
can use either remaining slot. The existing task priority and bounded duration
penalty remain. This is a reservation policy, not live preemption: a running
Demucs phase is not interrupted to service a newly arrived short job.

## Opt-in execution mode

Set these in the shared Rust service environment at a maintenance boundary:

- VIDEOROLL_V2_DUBBING_SLOTS=2
- VIDEOROLL_V2_DUBBING_LONG_MINUTES=30 (range 5–240 minutes)
- VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL=1 (default: off)

Restart API and worker together after stopping the old resident and verifying no
live native execution. Never switch the flag while resident execution is live.
Prepare the matching upstream runtime before resuming jobs. The existing runtime
migration guard refuses to replace backend code when unfinished native tasks
are recorded; stale native rows must be reconciled against exact task ownership
under maintenance rather than silently discarded.

In phase mode, a durable separation receipt gates TTS; a durable TTS receipt
gates CPU alignment and mixing. Demucs runs in a separate process, TTS retains
the existing resident model, and CPU audio work no longer holds either model
lane. One execution per task and one execution per phase are enforced by
cross-process locks. The original global GPU lock remains shared among phased
jobs and excludes whole-pipeline users that obey it. Legacy mode remains
available; Index-Echo is not changed.

The admission probe requires one NVIDIA GPU with at least 30000 MiB total
and 12000 MiB free before each model phase. This is a conservative headroom
check, not a hard CUDA memory quota. In particular, concurrent peak memory,
GPU throughput, quality and service interruption still need physical V100
acceptance tests before enabling this mode in production.

Tests:
- scripts/native/test_youdub_phases.py: phase boundaries, resume, independent
  locks and same-task fencing using isolated SQLite and real Linux processes.
- scheduler::tests::dubbing_long_short_admission_real_postgres: actual PostgreSQL
  admission, using a disposable local videoroll_test database and two slots.
