# Speech recognition in the C subtitle worker

Run `videoroll-c subtitle-worker` with the API's PostgreSQL database and storage root. Use `videoroll-c subtitle-tick TASK_ID WORKFLOW_ID` to process one eligible workflow. Keep one runtime responsible for the subtitle queue. For an ASR-only run set `translate_enabled` to false, disable parallel dubbing and set `youtube_subtitle_mode` to `off`. Unsupported downstream profiles can prevent the worker from claiming a job.

Translation follows the workflow configuration. Use `mock` or `noop` for offline processing. OpenAI requires an explicit provider and model. Set `translate_parallelism` to 1 for serial execution or 2–8 for parallel batches. Parallel OpenAI uses revision 9 checkpoints. Compatible revision 8 checkpoints resume serially. Index runs serially. RAG-enabled translation profiles remain outside this worker's supported set.

## Engine selection

The worker resolves the workflow and automatic profile against `subtitle.asr`. A specific engine override clears a saved model from a different engine. Set `asr_language` to `auto` for detection or supply a language code. Local engines also honor the configured default language. FFmpeg extracts 16 kHz mono audio.

| Engine | Audio sent per request | Overlap | Configuration |
| --- | --- | --- | --- |
| `external-whisper` | Full WAV | None | `external_whisper.base_url` and optional `SUBTITLE_EXTERNAL_WHISPER_API_KEY` |
| `groq-whisper` | 45 s FLAC | 5 s | `SUBTITLE_GROQ_WHISPER_API_KEY` |
| `cloudflare-workers-ai` | 30 s WAV as base64 JSON | None | `cloudflare_workers_ai.account_id` and `SUBTITLE_CLOUDFLARE_API_KEY` |
| `cuda-whisper` or `auto-local` | 120 s WAV | 5 s | CUDA Python bridge and local model |
| `openvino` | 120 s WAV | 5 s | C inference executable and local model |
| Generic endpoint with no explicit engine | 45 s FLAC | 4 s | `VIDEOROLL_V2_ASR_ENDPOINT`, `VIDEOROLL_V2_ASR_MODEL` and optional `VIDEOROLL_V2_ASR_API_KEY` |

Stored provider credentials take precedence over the provider-specific environment keys. The generic endpoint is the complete transcription URL. External Whisper accepts a base URL. Use HTTPS for remote endpoints. A Groq endpoint selects the Groq request policy. Groq retries transient failures up to five total attempts and shares HTTP 429 cooldowns through PostgreSQL. Set `GROQ_ASR_MAX_CONCURRENCY` and `CLOUDFLARE_ASR_MAX_CONCURRENCY` to limit concurrent uploads to 1–8 per provider (defaults 1 and 2). `GROQ_ASR_GATE_WAIT_SECONDS` defaults to 3600 and is bounded to 210–43200 seconds.

## Local runtime

For the production OpenVINO profile follow the [C release gate](../../../deploy/c/README.md).
Run `python3 /opt/videoroll/bin/preflight.py` as the worker user with the unit's
environment before `subtitle-worker` (the C unit uses `ExecStartPre`). This strict
profile requires Silero even though other standalone engines may omit it. Match
`VIDEOROLL_C_PREFLIGHT_MODEL` and `VIDEOROLL_C_PREFLIGHT_DEVICE` to the saved
`subtitle.asr` settings; defaults are `whisper-large-v3-int8-ov` and `GPU.0`.
The preflight checks the bundle, model graph/weight bounds, actual device discovery,
GenAI loading and a framed Silero inference. It does not compile a Whisper pipeline;
use the real transcription test below before promotion.

The build script enables authenticated ASR provider diagnostics by default. Set `VR_WITH_ASR_PROVIDER_TESTS=OFF` to retain preflight-only checks. Build the C backend with `sh tools/build-backend.sh /tmp/vr-c-asr-build`. Keep the following files together when copying the build. Local speech recognition needs no Rust executable, broker service or Cargo build.

- `videoroll-c` runs the API and worker commands.
- `videoroll-c-inference` decodes mono 16 kHz WAV and FLAC with `libsndfile.so.1`. It runs OpenVINO GenAI and Silero through their C APIs. Set `VIDEOROLL_C_INFERENCE` to an absolute path for a separate installation.
- `scripts/native/cuda_asr.py` and `scripts/native/gpu_cooperative.py` implement CUDA Whisper using Python, faster-whisper and CTranslate2. CMake copies both into the build tree. The interpreter defaults to `/DATA/videoroll-cuda-asr/venv/bin/python`. Override it with `VIDEOROLL_V2_CUDA_ASR_PYTHON`. Override the script with `VIDEOROLL_V2_CUDA_ASR_BRIDGE` and its NVIDIA library directory with `VIDEOROLL_V2_CUDA_LIBRARY_ROOT`.

Set `SUBTITLE_WHISPER_MODEL_DIR` to the local model root (default `/models/whisper`). CUDA requires a CTranslate2 directory containing `model.bin` and `config.json`. OpenVINO needs an exported Whisper model including `generation_config.json`. Its runtime defaults to `/opt/videoroll/runtime/openvino-2026.4.1`. Use `VIDEOROLL_V2_OPENVINO_RUNTIME`, `VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR` and the optional `VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE` to configure the libraries, compiled cache and detailed timing bridge.

The worker automatically enables optional silence screening and timestamp refinement when it finds `silero_vad_v6.onnx` and `libonnxruntime.so` under `VIDEOROLL_V2_SILERO_RUNTIME` (default `/opt/videoroll/runtime/silero-v6-ort-1.30.0`). Set `VIDEOROLL_C_ASR_VAD=0` to disable the optional pass. Groq skips uploads only on confirmed silence. The local models also have independent `openvino_vad_enabled` and `cuda_vad_enabled` settings.

The single-slot worker keeps separate CUDA, OpenVINO and VAD children on private length-prefixed pipes. It checks the job lease during GPU admission and inference. Cancellation, invalid frames, model changes and idle expiry trigger process cleanup. CUDA shares the dubbing fence under `VIDEOROLL_V2_YOUDUB_RUNTIME`. Standalone installations without the default dubbing directory use the storage root for this lock. OpenVINO uses `VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS` and coordinates memory reservations with the render worker. Map each `GPU.N` with `VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_N`. GPU 0 also accepts `VIDEOROLL_V2_ASR_RENDER_DEVICE` or `INTEL_GPU_RENDER_DEVICE`. Without a mapping GPU 0 uses only the resident slot lock. The worker publishes local counters and CUDA diagnostics in a locked, owner-only `.videoroll-c-asr.json` snapshot under the storage root. The API can also read the legacy status socket when no C snapshot exists.

## Recovery and output

YouTube `target` and `auto_source` modes try saved or downloaded captions first. A target-language match skips translation. If no captions are usable, recognition requires an eligible fallback profile. With no speech the worker records an empty result.

Each completed window is saved under `v2/sub/<task>/<job>/work/asr-00000.json` and subsequent numbered files. Revision 8 includes the input fingerprint, time offset, cues, words, VAD spans and language. The worker checks the lease and validates cached results before reuse. It upgrades compatible OpenVINO fingerprints, preserves interrupted CUDA batch journals and removes them after saving a complete window. Word timestamps drive overlap reconciliation when available. The fallback uses cue timing and text.

## Offline verification

Run from `backend/c` with FFmpeg installed.

```sh
sh tools/build-backend.sh /tmp/vr-c-asr-build
cmake --build /tmp/vr-c-asr-build --target vr_subtitle_asr_worker_test
/tmp/vr-c-asr-build/vr_subtitle_asr_worker_test
```

The worker test uses temporary audio, a downloader fixture and scripted inference responses. It exercises FFmpeg, admission contention, model reuse, lease cancellation, recovery, runtime reporting, captions and subtitle output. With the installed runtime libraries, FFmpeg flite and a C compiler, also run the following commands.

```sh
python3 tests/c_inference.py /tmp/vr-c-asr-build/videoroll-c-inference
VR_TEST_OPENVINO_DEVICES=1 VR_TEST_CUDA_SILENCE=1 /tmp/vr-c-asr-build/vr_subtitle_asr_worker_test
```

These checks use real Silero speech detection, OpenVINO device discovery and CUDA bridge silence detection. A deterministic ABI fixture exercises the Whisper generation parameters, offsets and metrics. To verify actual transcription, use an exported local Whisper model and the cached `pgvector/pgvector:pg18` image.

```sh
VIDEOROLL_C_TEST_BINARY=/tmp/vr-c-asr-build/videoroll-c \
VIDEOROLL_C_TEST_OPENVINO_MODEL=/path/to/whisper-large-v3-int8-ov \
python3 tests/subtitle_openvino_worker.py
```

This isolated test uses CPU by default. It generates speech with FFmpeg flite, starts the resident C subtitle worker and checks the transcript, subtitle files, checkpoint and render queue. Set `VIDEOROLL_C_TEST_OPENVINO_DEVICE` to use a different OpenVINO device.
