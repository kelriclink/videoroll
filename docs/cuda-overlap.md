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
