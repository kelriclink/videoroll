# CUDA Whisper ASR (v1)

The optional `cuda-whisper` backend uses Faster-Whisper as a minimal
CTranslate2 inference adapter. Rust owns all task orchestration, storage,
checkpoints, segment normalization and word-level stitching. OpenVINO
remains available and unchanged. CUDA does not share the OpenVINO IPC gate;
the existing CUDA worker caches one loaded model and evicts it after 60 s idle.

## Runtime

Linux, a single NVIDIA GPU (device 0), CUDA 12 cuBLAS and cuDNN 9 libraries.
Tested on Tesla V100-SXM2-32GB, driver 580.178.04, FP16. No CUDA Toolkit or
compiler is needed when installing the compatible prebuilt CTranslate2 wheel.
Do not install these packages into the YouDub environment.

Provision a separate Python 3.12 venv at /DATA/videoroll-cuda-asr/venv
and install scripts/native/cuda_asr_requirements.txt. The default library
directory points at the existing YouDub NVIDIA Python redistributables;
it can instead point at a separately maintained compatible library tree.

Environment overrides:
- VIDEOROLL_V2_CUDA_ASR_PYTHON: isolated Python interpreter.
- VIDEOROLL_V2_CUDA_ASR_BRIDGE: deployed scripts/native/cuda_asr.py.
- VIDEOROLL_V2_CUDA_LIBRARY_ROOT: directory containing cublas/lib,
  cudnn/lib, cuda_runtime/lib and nvjitlink/lib.
- SUBTITLE_WHISPER_MODEL_DIR: existing root of local model directories.
- SUBTITLE_CUDA_WHISPER_MODEL: CUDA default model, large-v3 if unset.
- VIDEOROLL_V2_YOUDUB_RUNTIME: shared GPU lock directory.

Select CUDA Whisper in the ASR defaults, automation profile or task
subtitle settings. Choose a local CTranslate2 model directory (large-v3
exists on link). FP16 default; INT8-FP16 optional and not yet benchmarked.
Beam size 1–8, default 1. Silero VAD uses the local VAD threshold.
Only bounded mono 16 kHz PCM16 WAV windows are accepted by the adapter.
No automatic network download or CPU fallback. The CUDA path does not
repeat the CPU timing VAD via the OpenVINO session pool.

## Admission and limitations

The CUDA subprocess acquires the same exclusive GPU fence as the existing
YouDub native pipeline for model load and each transcription request.
This conservatively avoids simultaneous active CUDA ASR and YouDub
inference. A warm ASR model can remain in VRAM briefly after a request.
Before loading a model it checks for at least 10000 MiB of free VRAM.
This is a headroom check, not a hard memory quota. Long YouDub GPU leases
can delay ASR; timeout remains bounded by the Rust request deadline.
Do not claim support for multiple NVIDIA GPUs or automatic load balancing
until explicit device mappings and simultaneous peak-memory tests exist.
CUDA and OpenVINO are independently selectable; no automatic backend
switching or production default change in this revision.

## Real V100 smoke test, 2026-12-02

Existing large-v3 model, FP16, beam 1, VAD on, real Chinese video excerpts.
30-second window: cold 24.193 s, warm 0.849 s (35.34x).
120-second window: cold 25.428 s, warm 2.415 s (49.68x).
Both repeated transcriptions were identical. GPU process memory 4100 MiB;
the separate VoxCPM2 resident used 5894 MiB and remained idle.
These are short-window tests, not matched OpenVINO quality or whole-video
throughput comparisons. No production service was restarted.
