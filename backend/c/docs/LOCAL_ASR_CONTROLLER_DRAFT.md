# B125 local Whisper ASR lifecycle (source-only draft)

Base B112 3e25a85954dfb5e7058bd8f9d8f01aeff55ee550. B121 OpenVINO
embedding private owned-process seam is separate; no duplication of its
spawn/kill code. This source has no concrete process, GPU, file or
model adapter and no live activation. No build/test, actual IO, PG,
runtime or API inventory change. The controller is hard held unless
VR_WITH_UNQUALIFIED_LOCAL_ASR is explicitly numeric 1 (no target sets
it), plus future independently qualified operator/exclusive broker and
complete owned callback seam. Pure typed request plan only has no IO.

## Source mapping

- rust/src/local_inference.rs::asr_settings and model_identity; media/asr.rs
  run_asr local branch: qualified model/audio paths, job id/language,
  exact CUDA/OpenVINO option defaults and clamps, CUDA model.bin revision
  tuple and bridge SHA, directory dev/inode/mtime/nsec, original identity
  field projection incl missing null. Typed artifact proof and full
  runtime identity fingerprint come from trusted caller, not request.
  Local canonical root/model files, runtime binary/bridge/lock/env and
  audio path/fd ownership must be re-verified by operator callback.
  No arbitrary command line or source model path lookup. CUDA durable
  checkpoint flag preserved but requires explicit checkpoint ownership;
  adaptive bursts held, gpu_burst fixed false internally.
- rust/src/asr_broker.rs::Broker::infer/RequestGuard: max32 aggregate
  inflight, separate OpenVINO/CUDA pools each two semaphore permits,
  OpenVINO INT8 concurrency2 uses one, otherwise two; physical OpenVINO
  admission acquired before pool wait, CUDA runtime-owned lock through
  process seam. FIFO order after physical admission, queued/running/
  completed/failed/canceled/admission_expired/time totals. Independent
  1800s admission then execution timeout clamp1000..1800000ms.
  No hardware lock simulated as success: actual callback contract must
  verify artifact/physical admission and owned process before exchange.
- rust/src/local_inference.rs::Session::exchange: fixed big-endian
  4-byte nonempty frame, request cap256KiB/response12MiB, complete single
  frame only, canonical JSON decode, exact ok/result and CUDA GPU not
  ready marker. Broker diagnostics queue wait projected. OpenVINO
  AsrResponse typed segment numeric/text and optional fields checked;
  CUDA raw result returned for existing later recognition normalization
  (future worker integration held). No audio processing or model output
  invented.
- Native session residency: separate pools, checkout exact identity,
  reap conflicting idle identities under mutex before replacement,
  preserve one warm idle child per identity and bounded idle pool
  capacity, duplicate child reaped. External timer calls poll_idle;
  monotonic deadline and current locked idle slot ensure no stale timer
  action. CUDA optional unload request at 15..300s before final idle,
  fixed kind=unload framed exchange, retry5s when loaded still true,
  final reap. No global worker I/O implementation. On exchange/cancel/
  timeout error reap active child; exact opaque handle ownership required.
  Explicit owned DONE/NO_EFFECT/UNCERTAIN acquire/spawn outcomes; invalid
  or unknown ownership poisons even without any returned handle. Reap
  and physical release consume only on confirmed true. Uncertainty
  poisons scheduler, retains any handle and physical guard rather than
  releasing uncertain device or retrying stale PID. Per-call physical
  guard is distinct from the resident child's whole-lifetime device lock.
  Spawn/exchange/acquire admission linearizes under lock after current
  poison/closing/deadline/cancel checks; already admitted callbacks may
  remain in flight (no assertion of asynchronous cancellation).
  External owner serializes close against new calls/status, only close
  no inflight and confirmed reap. No broad process signals.

## Held qualification

- Actual broker socket/owner.lock/private UID+socket auth, process spawn
  exact executable/bridge/root/FD/env-isolation, pidfd or equivalent exact
  child lifecycle, CUDA lib/VRAM/runtime ownership and hardware admission,
  OpenVINO shared exchange capacity across embedding/VAD/B121, user/audio
  trusted file ownership and model revision/fingerprint, actual checkpoint
  and Worker lease/receipt, all need independent qualification. This
  controller relies on opaque trusted operator callback contract rather
  than duplicating process lifecycle implementation; no HTTP exposes it.
- Idle poll must be scheduled by actual owner, not just called on demand;
  real unload/exchange cancellation, physical guard release and poison/
  quarantine operator recovery, FIFO concurrent waiters, shutdown and
  timeout behavior must be synthetic-differential tested. Adaptive GPU
  burst state and memory admission are held, as are B121 embedding/VAD,
  real backend selection/telemetry, Rust waiting job id list and live
  resident PID status. Returned stats are internal scheduler counters,
  not existing queue HTTP DTO or inventory promotion.
- Exact serde JSON stored/response numeric/depth/shape, runtime env and
  identity equality, non-ASCII or malformed paths/options, CUDA result
  timing confidence normalization, external ASR coexistence and shared
  GPU admission require actual qualification. Conservative stricter
  ownership/cleanup behavior not claimed identical to Rust error edge
  cases. No real model/provider/file or process execution permitted.
