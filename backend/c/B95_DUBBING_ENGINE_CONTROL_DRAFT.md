# B95 dormant native dubbing engine control

Source-first comparison: `rust/src/youdub_control_v1.rs::{EngineControl,configure_native,status,active_jobs,checked_runtime,control_config,write_control,start_resident,stop_resident}` and `rust/src/media/dubbing.rs::{echo_selected,echo_path,echo_installed,echo_model_revision,echo_selected_revision,echo_revision,echo_health}`. Echo original branch requires enabled bool, optional resident/restart/model, forbids resident and restart/model while disabled, exact backend selector, fixed 2B/9B revisions/export markers, runtime lock, scheduler job-claim advisory lock and active/claimed guards. It commits paused admission before fixed service action, stops before switching/restart, writes selected model atomically and fsyncs directory, starts no-block; only then marks new starting UUID, drops lock and returns actual status. Failure after paused commit must not resume jobs or blind-retry process action.

This source-only draft implements that orchestration using existing DB/status APIs, strict typed JSON shape, fixed model/verb enums, anchored no-follow runtime/lock/selection paths, trusted owner/mode metadata, bounded reads, nonblocking flock, transactional guards and generation write, fixed /usr/bin/systemctl argv only with empty env and closed inherited FDs, parent-death and cancel/timeout on own unreaped child, no signal to arbitrary service/host PID. It admits no HTTP path and no caller-controlled command/path. The public draft function itself has a hard-false source authority gate after bounded typed parsing and before any environment, filesystem, DB, or process access: even a mistaken direct call returns 501. No repository target or environment variable enables it. It intentionally keeps additional conservative holds: no symlink/writable/untrusted ancestry, bounded revision/JSON/depth and safe file metadata; operator model export trust may reject a deployment that Rust follows; no raw stderr from systemctl; cancellation never guesses process outcome; a killed systemctl may already have changed the unit, so paused gate stays durable. Runtime/kernel uninterruptible wait and exact state/response qualification remain pending. `starting` update additionally requires the paused record; no other actor's gate is silently overwritten.

Native YouDub branch is explicitly held after typed model-selection refusal: exact runtime flock and existing control.json semantics, provider/MOSS installation, queued/running guard, exact resident PID/starttime/bridge identity and socket ping, GPU lock free checks, typed startup/shutdown/rollback (including already-started resident if control-file write fails), status and cancellation are not simulated. Do not link this branch to an HTTP write until complete. At B95 the route remained not_started; no registry, auth, config, schema or production changes.

Deferred qualification: offline compile, isolated synthetic DB and owned runtime/selection tree under a trusted non-writable parent, fixed non-production mock of process boundary in an independently reviewed test-only adapter, reference Rust source/differential guards, every stage failure/rollback/paused persistence and exact status, concurrent lock and scheduler race, no actual systemctl/GPU/model/Worker or real runtime. Raw ingress must be proved independently before any HTTP activation. This draft has not been compiled or run. Do not invoke its control function against real runtime/database.

## Resumed V1 pre-effect admission

`PUT /api/v1/settings/dubbing/native` now reaches only
`vr_dubbing_engine_control_preflight` after the existing orchestrator
admin/internal auth and strict Axum-compatible MIME check. The bounded
workdir-worker slot owns the request bytes. This does not call the dormant
operator or read any path/DB/process state. Rust `EngineControl` supports
named and positional Serde fields (required `enabled`, defaults for
`resident`, `restart`, `model`), and rejects duplicate known fields. The
Rust `echo_selected` exact environment selector determines the pre-effect
400 errors: resident supplied or restart/model while disabled in Echo,
and any non-null model selection in YouDub. Valid requests are explicitly
501; model/install validation that follows runtime checks is not guessed.
In particular, YouDub disable and nonresident settings still invoke
`stop_resident` in Rust, so absence is not inferred from control JSON and
no configuration file is written without the producer/launch/process
owner that protects the original full operation.

The new source fixture `tests/dubbing_engine_preflight_http.py` uses isolated
private PostgreSQL, both Rust/C API roles, explicit hashes, exact error
DTOs, syntax/typed status and MIME, auth, C-only 501 holds, unchanged
settings/job ledger and trace-backed process cleanup. Do not execute any
valid effectful body against Rust in this fixture. Generic extraction
error detail, unusual/raw URI handling, overlarge/deep JSON and complete
runtime operator/write/readback remain unqualified. Registry is now
`partial` / `inventory_only`. This wave did not compile or run tests.
