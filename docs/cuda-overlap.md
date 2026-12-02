# V100 multi-model overlap experiment

2026-12-02, link, V100-SXM2-32GB. Production revision 35b28db.
The experiment obtained both exclusive production GPU/native-pipeline
locks and confirmed no other CUDA work was resident. No production
service restart or model/configuration change was performed.

## Measured results

Same warm models, inputs and settings, serial and concurrent schedules.
ASR: four repeated 120 s windows, Large-v3 FP16, beam 1, Silero VAD.
Demucs: 15 s real remix, htdemucs_ft, SHIFTS 3.
VoxCPM2: 32 clips, FP16 microbatch, fixed seed and reference, 123.84 s output.
The ASR text matched, all generated audio clips were valid, and all
Demucs stem tensors were finite. No OOM.

| Model | Serial seconds | Parallel seconds |
| --- | ---: | ---: |
| CUDA ASR | 9.919 | 19.220 |
| Demucs | 5.487 | 15.026 |
| VoxCPM2 | 13.355 | 15.904 |
| Total wall clock | 28.762 | 19.223 |

Sampled NVML GPU peak 13,511 MiB. Parallel wall time -33.2%; reciprocal
throughput +49.6%. This is one short-window workload, not a production-wide
throughput claim. GPU process scheduling adds contention: Demucs is
particularly sensitive. Peak sampling may miss short-lived allocations.
Loading and warmup are excluded; model loading was slow due to shared disk
activity. Results under the benchmark directory on link are not tracked
as source files.

## Experimental admission

VIDEOROLL_V2_CUDA_ASR_OVERLAP=1 opts in. Default off. Requires phased YouDub
and not Index-Echo; the tested ASR profile is large-v3 FP16, beam 1,
device 0, at most 120 seconds. Other ASR profiles keep exclusive access.
A shared legacy GPU lock plus an independent ASR lane permits overlap
with existing single Demucs and VoxCPM2 lanes. The broker uses the same
shared-mode observation, checks capacity and headroom before automatic
selection. Existing YouDub 12,000 MiB free-memory check is retained.
Cold ASR requires 10,000 MiB free; warm requests 6,144 MiB, with bounded
memory wait. Legacy and benchmark exclusive holders exclude all lanes.

Static planning envelopes: ASR 6,144 MiB; Demucs 8,192 MiB; VoxCPM2
12,288 MiB; reserve 4,096 MiB. Total 30,720 MiB. These are conservative
planning numbers including idle residents, NOT allocated or enforced
CUDA quotas. Free memory checks are observations, not atomic reservations,
and cannot prevent every allocation race. Do not enable for an arbitrary
model, larger batch, other GPU workload or unverified profile.
The settings page displays the experimental mode and budget.

## Release gate

No production enablement until larger tests (actual 600 s Demucs chunks,
representative long text/reference batches, repeated concurrent requests,
cold model start, cancellation/OOM recovery) and production admission
validation. Longer ASR waits and a full CUDA/YouDub overlap may degrade
latency; prefer short-window ASR bursts and avoid reducing quality.

Run the experiment under the service account with compatible local models
and explicit audio paths:

    /DATA/youdub-runtime/venv/bin/python scripts/native/benchmark_cuda_overlap.py \
      --output /DATA/youdub-runtime/overlap-test \
      --asr-audio /path/to/120s-pcm16-mono-16k.wav \
      --mixture /path/to/15s-stereo-mixture.wav \
      --reference /path/to/voxcpm-reference.wav

It refuses to start when production locks or GPU compute are occupied.
The updated script samples actual free memory for the emergency stop.

## ASR burst scheduling experiment (2026-12-02 16:51–16:57 CST)

Run the same benchmark with --burst --trials 2. Three warm model
processes are retained throughout. Each trial has four repetitions of
the same 120-second ASR sample, two 15-second Demucs computations
(SHIFTS 3), and two VoxCPM2 batches of 32 (247.68 s output total).
Trial order is reversed for the second repetition. Exclusive production
locks are held during the isolated experiment.

Parallel releases all work immediately; each dubbing lane starts its
second unit independently. ASR first runs all four ASR requests before
releasing both dubbing lanes. Boundary insertion waits for both first
dubbing units, executes the ASR burst exclusively, and releases the
second dubbing units. No GPU process is forcibly suspended. Completion
times are elapsed from the start of each trial and include scheduling
wait; compute times only cover the released units.

| Mode (mean of 2) | ASR completion | ASR compute | Demucs completion | TTS completion / makespan |
| --- | ---: | ---: | ---: | ---: |
| Parallel | 23.908 s | 23.906 s | 27.770 s | 33.211 s |
| ASR first | 9.932 s | 9.908 s | 29.490 s | 42.388 s |
| Boundary insertion | 25.767 s | 10.042 s | 36.099 s | 40.831 s |

ASR first lowers ASR completion latency 58.46%, increases overall
makespan 27.63% (throughput -21.65% approximately). Boundary insertion
is worse than parallel in both ASR latency (+7.78%) and makespan
(+22.94%). All six trials produced identical first-window transcript
text and identical aggregate TTS durations; all 384 clips were finite
and non-silent; all Demucs outputs finite. Sampled peak 13,511 MiB in
each trial; no OOM. The test is not a quality equivalence benchmark.
Raw timing JSON: /DATA/youdub-runtime/cuda-burst-20261202-1651/burst-results.json.

Recommendation: preserve parallel throughput by default when qualified,
and reserve short ASR-first bursts for subtitle latency-sensitive work.
Consider a bounded quantum of 2–4 windows and a fairness limit as
future policy, not as measured optimum. Do not attempt SIGSTOP or
preemption inside an active GPU kernel. The boundary test models
short work units, whereas production Demucs commits 600 s chunks;
actual waiting latency could be much longer. Production implementation
would require cooperative lane admission at safe chunk/batch boundaries,
not simply a change to the existing whole-job lock. No production
configuration or deployment was changed by this benchmark.

## Adaptive cooperative admission prototype

The new prototype is opt-in and remains disabled in production. It requires
VIDEOROLL_V2_CUDA_ASR_OVERLAP=1, VIDEOROLL_V2_CUDA_ASR_ADAPTIVE=1 and phased
YouDub. Existing non-phased/exclusive modes are retained. All Worker/API/
resident processes must use the same release and environment before enabling.
Never enable only the ASR side against old, non-cooperating YouDub processes.

The ASR broker normally requests shared compute. It considers a warm,
eligible Large-v3 FP16/beam-1 CUDA request for priority when at least two
window requests (including the current one) are queued, or the current
request has waited at least 5 seconds for the pool. The broker overrides
any client-supplied priority flag. An ASR group allows at most four
priority attempts and a 15-second soft elapsed budget; requests release
the gate at the end of each window, not across IPC calls. A group is not
a guaranteed reservation of four consecutive windows. After four attempts
or a budget overrun, wait 20 seconds before attempting another priority
group. A cold load or a failed/canceled attempt counts toward the budget
but cannot obtain a warm-model exclusive compute lease.

A shared lock on the compute gate covers normal ASR, Demucs chunks
and VoxCPM2 batches, including prompt preparation and retry splits.
YouDub resident loading also uses the gate. The legacy whole-stage
GPU fence and existing independent phase locks remain in place.
Priority obtains an exclusive intent lock and then exclusive compute
lock, draining active shared units; no new shared unit can bypass it
while draining. Try for at most 2 seconds, then release intent and fall
back to shared admission. All locks release on process exit. Never use
SIGSTOP or force a running GPU kernel to yield. The soft budget is
checked between windows and cannot bound the runtime of one kernel.
The 20-second cooldown prevents repeated priority drains, not a hard
GPU time entitlement or guaranteed dubbing latency.

Demucs still uses the existing 600-second persisted chunks; its compute
gate now covers internal model transfers, individual split-window forwards,
GPU weights and overlap accumulation/copy operations, not the outer chunk.
CUDA synchronization before lease release prevents asynchronous kernel
work from leaking into the ASR priority interval. CPU accumulation and
checkpoint persistence remain unchanged. The original fallback TTS path
uses a shared lease around the entire call; batched TTS uses one per batch.
No chunk sizes, overlap, SHIFTS, model parameters, or checkpoint identities
are changed. The gate is only supplied for the existing CPU-mixture,
split-inference CUDA path; unsupported cooperative input is rejected.
A long TTS batch or slow Demucs unit can still cause priority fallback.
Static VRAM envelopes and sampling checks are unchanged, not CUDA quotas.
This does not remove the larger-workload release gate described above.

Web status: enabled, requested priority windows, granted exclusive
windows, parallel fallbacks, other outcomes, group attempts, and remaining
cooldown. Counts are broker-lifetime statistics; non-priority work is
tracked in existing per-backend counters.

Validation: test_gpu_cooperative exercises real cross-process shared
overlap, bounded fallback, exclusive intent preventing new entrants,
process-death lock release, warm-only priority, and legacy behavior.
Existing Demucs receipt recovery, SQLite contention, TTS alignment,
phase scheduling and mixed-audio tests also run. No production GPU is
interrupted; real adaptive long-load throughput remains unverified.


### Fine-grained Demucs gate validation

The checked-out Demucs recursion was exercised with real PyTorch CPU tensors,
two lightweight models, three random shifts and overlapping split windows.
With identical seeds, gated and original output tensors and the full callback
sequence were exactly equal (113 forwards, 244 leases). Exceptions release
the gate; unsupported non-split requests are rejected. All 17 Python
regression tests and two Rust burst-policy tests passed. The Rust type check
and web production build also passed in the preceding implementation round.

The new benchmark_demucs_compute_gate.py is a reproducible real-pretrained
V100 A/B harness. It acquires both production fences exclusively, requires an
idle GPU, compares identical input copies and seeds with/without gates, and
records wall time, maximum and median compute-unit duration, allocator peak
and per-stem error. It supports audio excerpts up to 600 seconds. The attempt
on 2026-12-02 was skipped because production still held the GPU lock, so real
model output equivalence, fine-grained gate overhead and long-load ASR latency
remain unverified. Do not enable the experimental profile on that basis alone.


## Production qualification (2026-12-02)

The real V100 acceptance harness scripts/native/benchmark_cuda_adaptive.py
exercised the actual Rust broker and deployed Demucs/VoxCPM2 implementations
with an isolated socket and compute gates. An exclusive production GPU,
pipeline and resident-launch fence allowed the verified idle VoxCPM2 resident
to be released without interrupting the three existing video encoders.
Test configuration: Large-v3 FP16 beam 1, htdemucs_ft SHIFTS 3,
VoxCPM2 FP16 batch 32. All source audio fixtures are local to link.

* A/B with 60 s actual stereo input: original 18.246 s; gated 18.187 s;
  four stems bit-identical; 300 leases; maximum 0.139 s, median 0.00654 s.
  Single pair, not a statistically significant acceleration result.
* One real 600 s Demucs block concurrent with four TTS batches and two
  ASR waves: 235.218 s separation, 2,508 compute leases, maximum 0.517 s,
  median 0.00988 s, cumulative gate wait 12.781 s. All four stems finite.
* 128 valid synthesized clips totaling 683.52 s, 114.234 s total batch
  wall time (overlaps other work). Eight queued ASR requests over repeated
  120 s windows succeeded and transcript hashes matched warmup.
* Actual broker requested five priority windows: three granted, two
  safe parallel fallbacks while TTS held its batch boundary, zero other.
  Three successful warm burst windows took approximately 2.88, 3.21,
  2.95 s by adjacent completion times. A cold request after idle eviction
  took 53.51 s, including concurrent model load/inference and queue time.
* Sampled GPU maximum 15,195 MiB; minimum reported free 17,300 MiB;
  no OOM, no errors. Total long-workload wall time 236.03 s.

Evidence: /DATA/youdub-runtime/adaptive-20261202-1851/acceptance.json.
The harness exited successfully and the accelerator returned to 0 MiB used.
This qualifies the tested profile for opt-in production activation with
existing conservative memory gates, bounded priority and exclusive fallback.
It does not establish a universal throughput gain or a hard VRAM quota;
larger or different models, nonstandard ASR parameters, and prolonged
mixed production load still need monitoring. TTS validation checks finite,
non-silent clips rather than human-perceived quality. Only the 60 s Demucs
sample is bitwise A/B; the 600 s run checks successful finite output.
