# Shared local rendering admission and P2 continuation

## Motivation

The 2026-12-02 seven-video production batch showed mean P1 hardware
admission wait of 13.65 min versus 6.05 min encoding. P2 averaged 10 min
hardware wait and 3.46 min encoding. Native audio inference was already
separate from the A380 physical lock, but the waiting P2 still held a
dubbing workflow slot.

## Durable handoff

A successful local audio-only YouDub operation now returns
`StageOutcome::LocalRenderReady`. The existing operation_inbox row is
returned to pending with a cleared lease, its native task ID and source pin
unchanged, and its normal handoff claim attempt refunded. The readiness
marker, estimated render seconds, and handoff timestamp are stored in
result_json. No extra business table is required.

The handoff must have a current lease, matching workflow/task/generation,
a live parent, and no prior readiness marker. A second claim of this
same operation uses the shared render admission count, not the native
dubbing or extra CPU admission count. It validates the same source pin
and completed native status and does not start inference or take the
native GPU slot. Missing or changed inputs fail closed. Pausing releases
the current lease and preserves readiness; the original render receipt
and immutable asset proofs govern replay. An already started encode is
not preempted by arrival of a shorter one. No remote renderer or
Index-Echo handoff contract is replaced by this path.

The cap is VIDEOROLL_V2_RENDER_SLOTS for admitted P1 and local-ready P2
operations combined. New dubbing admissions are also throttled when
there are at least max(4, 2 * render_slots) ready local P2 operations;
already admitted audio tasks may finish, so this is not a strict
artifact-count quota.

## Ordering

The durable claimant first considers task priority and then bounded
age-adjusted estimated cost. P1 jobs without a stored estimate use
duration as the initial proxy. Ready P2 jobs have an actual media probe
estimate. Once a GPU encode is admitted, both enter the same per-DRM
queue with a cost estimate derived from duration, pixel count, frame
rate and codec. The 1080p30 AV1 reference heuristic is 2.5x realtime,
with bounded resolution/frame-rate multipliers. It is a heuristic,
not a measured prediction for every encoder setting.

The device queue ranks tickets by enqueue timestamp + min(estimated
compute seconds, 1200). The selector lock serializes selection and
ticket creation. Each pending ticket has an owner flock; cancellation
removes its ticket and dead processes leave reclaimable tickets. The
VIDEOROLL_V2_RENDER_SLOTS setting (1–6, default 1 if unset) bounds
shared durable node admission; independent device profiles cap each GPU at 1–3.
NVIDIA HEVC may explicitly select 8-bit or Main10; omitted bit depth follows source.
NVENC auto mode derives VBR from the selected video-stream bitrate × 1.5,
with a pixel-rate floor (HEVC 0.024, H.264 0.032 bits/pixel/frame),
rounded to kbps and bounded to 0.25–120 Mbps. Missing metadata or a failed
automatic VBR attempt falls back to CQP (configured QP, default 23).
These are conservative heuristics, not measured perceptual quality guarantees.
Slot zero
retains the original lock path. The scheduler no longer reserves an
idle slot for hypothetical short jobs; priority and bounded aging order
the next available claim, without preempting running encodes.
Three configured lanes permit three concurrent encoder processes, but
actual hardware stability and aggregate throughput require production
hardware qualification. Drain old workers before changing the lane cap.

## Monitoring and rollback

The task queue includes local_render_ready, estimated_render_seconds,
and observed_render_queue_seconds. Native dubbing counts exclude ready
P2 render continuations. Device admission and encoding metrics are still
reported separately. Successful P2 output cleanup selects the actual
hard/soft subtitle layout directory after immutable output installation.

No schema migration is needed. An older controller does not interpret
the new readiness marker as a separate lane; use the normal pause and
drain procedure for rollback. Existing model inputs and receipts remain
the authoritative checkpoints.

## Other performance changes

CUDA idle residency defaults to 300 s instead of 60 s, configurable
with VIDEOROLL_V2_CUDA_ASR_IDLE_SECONDS (30–900 s). The broker status
and ASR page expose the effective setting. This trades idle VRAM for
fewer cold loads; it does not make model compute intrinsically faster.

Translation sends authoritative terminology constraints once rather than
duplicating them inside the reference context, parses the response JSON
once, and clarifies per-row translation instructions. All existing
quality, targeted repair, context budgeting and checkpoint checks are
retained. No measured provider throughput improvement is claimed yet.

Demucs dual-model ensemble execution remains an experimental harness,
not a production adapter change. It preserves explicit random shift
draws, per-model weighting and accumulation order, and bounds concurrent
models to two. Run a GPU comparison only with an isolated idle GPU.
Do not lower SHIFTS or enable concurrent ensemble execution without
real-model quality and memory validation.

## Reproduction

- Rust: scheduler::tests::unified_render_admission_real_postgres
  (requires a disposable videoroll_test PostgreSQL instance).
- Rust: media::hardware_admission::tests.
- scripts/native/test_p2_local_render_handoff.sh <Rust lib test binary>:
  isolated database, simulated completed native audio, real local
  encoder, output replay, soft-subtitle and copy-mode validation.
- scripts/native/test_asr_broker.py --binary <binary> --idle-test:
  simulated model processes, real Rust broker and idle timers.
- scripts/native/test_demucs_ensemble.py: tiny deterministic model bag
  regression; scripts/native/benchmark_demucs_ensemble.py: real GPU
  experimental comparison, refuses occupied accelerators.


## Qualification on 2026-12-02

- Full Rust test harness: 329 passed (environment-gated integrations
  separately executed). Real PostgreSQL shared renderer and handoff
  tests passed, including duplicate handoff rejection and stale leases.
- Isolated real A380 local P2 test with a completed-audio fixture:
  9 s source, 4.108 s transcode, 0.023 s device wait; AV1 video,
  AAC 48 kHz stereo, soft-subtitle and copy paths, replay and single
  native create confirmed. No model inference was repeated.
- Translation database/HTTP recovery plus context and quality tests:
  10 passed. No live provider speed claim.
- Compiled broker with simulated model processes: default 300 s
  retains the identical resident PID after 65 s; configured 30 s
  expires correctly and a new request resets the eviction timer.
- Production web build and targeted lint passed.
- Demucs first real dual-model experiment failed output tolerance.
  Investigation found zero-valued sinusoidal position shifts consume
  Python random draws in every forward. The experimental planner now
  reproduces that interleaved draw sequence, rejects unsupported
  random positional shifts and sparse attention, and passes a dedicated
  position-dependent test.
- Repeated 30 s htdemucs_ft isolated GPU A/B, SHIFTS=3, four models,
  two streams: original 10.346/10.255 s, parallel 6.680/6.640 s.
  Mean elapsed 10.300 vs 6.660 s (35.3% reduction). Both trials
  bitwise identical. Maximum PyTorch allocated peaks 652.3 vs
  1058.0 MiB; these are allocator values, not whole-card VRAM.
  Evidence /DATA/youdub-runtime/demucs-ensemble-20261202-2235/results.json.
  The ensemble prototype remains disconnected from production. Long
  600 s chunks, cooperative GPU leases, cancellation, and concurrent
  ASR/TTS memory/throughput still require qualification.


## Qualified dual-model Demucs production profile

Enable with VIDEOROLL_DEMUCS_ENSEMBLE_WORKERS=2 in the native service
environment, with the existing adaptive CUDA cooperative gates enabled.
Default is serial. The qualified htdemucs_ft profile uses four original
models, SHIFTS=3, two concurrent model streams, the original split/overlap
algorithm and the exact sequential random-shift sequence. The process
advances its Python RNG to the original sequential post-window state.
Checkpoint identity and 600 s ownership remain unchanged. Each stream
synchronizes before releasing its compute lease; the ASR intent gate
still drains both active units before exclusive admission. Per-model
output accumulation retains the original order.

Requires a CUDA device with at least 30 GiB total and 8 GiB free at
window admission. Unsupported models and low memory use serial inference;
a CUDA OOM joins both workers, restores the RNG, clears the cache and
retries the uncommitted window serially. Other failures propagate.
The existing memory budget is not a hard allocator quota.

Acceptance (2026-12-02, V100, actual htdemucs_ft, actual broker and
VoxCPM2, unchanged production inputs):
- 60 s original 17.835 s, dual 11.815 s, all four stems bitwise equal.
- 600 s serial with other models resident but not computing: 166.805 s.
- 600 s dual under queued ASR and four TTS batches: 172.396 s, all four
  stem SHA-256 hashes identical to serial, 2508 compute units, maximum
  unit 0.553 s. The workload conditions differ; this is not a paired
  throughput comparison under identical concurrency.
- Eight 120 s ASR requests succeeded, identical transcript hashes;
  three actual burst grants. 128 valid TTS clips (683.52 s).
- Total mixed workload 175.195 s; sampled whole-GPU peak 21678 MiB,
  minimum free 10817 MiB; no OOM. PyTorch Demucs peak allocated
  1139.83 MiB. TTS validation checks valid audio, not subjective quality.
- 20 regression tests passed, plus two additional tests covering
  aggregate callbacks/RNG continuation and injected OOM/low-memory
  fallback. Real GPU OOM was not deliberately induced.
Evidence: /DATA/youdub-runtime/ensemble-accept-20261202-2244/acceptance.json.

Run benchmark_cuda_adaptive.py --ensemble for long-load qualification.
Set the flag to 1 and safely restart the native service to revert.
The serial option and prior checkpoints remain compatible.
