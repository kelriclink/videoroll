#!/usr/bin/env python3
"""CUDA-only Whisper inference subprocess. Rust owns admission, tasks and storage.

Protocol: 4-byte big-endian length followed by JSON, identical to native
OpenVINO IPC. No HTTP listener, database, network download or CPU fallback.
"""
from __future__ import annotations
import fcntl
import json
import math
import os
import struct
import subprocess
import sys
import wave
from pathlib import Path

MAX_REQUEST = 256 * 1024
MAX_RESPONSE = 12 * 1024 * 1024
_MODEL = None
_KEY = None


def read_frame(stream):
    header = stream.read(4)
    if not header:
        return None
    if len(header) != 4:
        raise EOFError("truncated header")
    length = struct.unpack(">I", header)[0]
    if not 0 < length <= MAX_REQUEST:
        raise ValueError("request frame size")
    data = stream.read(length)
    if len(data) != length:
        raise EOFError("truncated body")
    return json.loads(data)


def write_frame(stream, data):
    payload = json.dumps(data, ensure_ascii=False, allow_nan=False).encode()
    if len(payload) > MAX_RESPONSE:
        payload = b'{"ok":false,"error":"response_too_large"}'
    stream.write(struct.pack(">I", len(payload)))
    stream.write(payload)
    stream.flush()


def transcribe(request):
    global _MODEL, _KEY
    if request.get("kind") != "asr" or request.get("engine") != "cuda-whisper":
        raise ValueError("unsupported request")
    root = Path(os.environ["VIDEOROLL_CUDA_ASR_MODEL_ROOT"]).resolve(strict=True)
    model_path = Path(request["model_path"]).resolve(strict=True)
    if model_path == root or not model_path.is_relative_to(root) or not (model_path / "model.bin").is_file():
        raise ValueError("invalid CTranslate2 model")
    audio = Path(request["audio"]).resolve(strict=True)
    if not audio.is_file():
        raise ValueError("invalid audio")
    # The Rust pipeline extracts each window as PCM16 mono at 16 kHz.
    # Decode that bounded contract directly, avoiding PyAV's codec/version
    # dependency and any implicit resampling.
    import numpy as np
    with wave.open(str(audio), "rb") as wav:
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate(), wav.getcomptype()) != (1,2,16000,"NONE"):
            raise ValueError("expected mono 16 kHz PCM16 WAV")
        frames=wav.getnframes()
        if not 0 < frames <= 16000*600:
            raise ValueError("audio window outside supported duration")
        samples=np.frombuffer(wav.readframes(frames),dtype="<i2").astype(np.float32)/32768.0
        if len(samples)!=frames:
            raise ValueError("truncated PCM window")
    index = int(request.get("device_index", 0))
    precision = request.get("compute_type", "float16")
    if index < 0 or index > 31 or precision not in ("float16", "int8_float16"):
        raise ValueError("invalid CUDA device or precision")
    beams = max(1, min(8, int(request.get("num_beams", 1))))
    language = request.get("language", "auto")
    language = None if language in ("", "auto", None) else language
    key = (str(model_path), index, precision)
    # The legacy and phased YouDub runners both obey this GPU fence.
    # CUDA ASR does not take the OpenVINO exchange lock or DRM lane.
    lock = Path(os.environ["VIDEOROLL_CUDA_ASR_GPU_LOCK"])
    with lock.open("a") as gpu:
        fcntl.flock(gpu, fcntl.LOCK_EX)
        import ctranslate2
        from faster_whisper import WhisperModel
        if index >= ctranslate2.get_cuda_device_count():
            raise RuntimeError("CUDA device unavailable")
        if precision not in ctranslate2.get_supported_compute_types("cuda", index):
            raise RuntimeError("CUDA precision unavailable")
        if _KEY != key:
            # Fail closed if other residents consume the headroom needed to
            # load large-v3. Device index is relative to CUDA_VISIBLE_DEVICES.
            # The single-GPU host is explicitly checked; multi-GPU admission
            # must supply a physical-device mapping before enabling it.
            gpu_info = subprocess.check_output(
                ["nvidia-smi", "--query-gpu=memory.free", "--format=csv,noheader,nounits"],
                text=True, timeout=5
            ).splitlines()
            if len(gpu_info) != 1 or index != 0:
                raise RuntimeError("CUDA ASR v1 requires a single visible physical GPU")
            if int(gpu_info[0]) < 10000:
                raise RuntimeError("CUDA ASR insufficient free VRAM")
            _MODEL = None
            _KEY = None
            _MODEL = WhisperModel(str(model_path), device="cuda", device_index=index,
                                  compute_type=precision, cpu_threads=4,
                                  num_workers=1, local_files_only=True)
            _KEY = key
        segments, info = _MODEL.transcribe(
            samples, language=language, beam_size=beams,
            word_timestamps=True, condition_on_previous_text=False,
            vad_filter=bool(request.get("vad_enabled", True)),
            vad_parameters={"threshold": float(request.get("vad_threshold", .5)),
                            "min_silence_duration_ms": 400, "speech_pad_ms": 400},
        )
        result = []
        for segment in segments:
            text = segment.text.strip()
            if not text or not math.isfinite(segment.start) or not math.isfinite(segment.end) or segment.end <= segment.start:
                continue
            result.append({"start": segment.start, "end": segment.end, "text": text,
                           "avg_logprob": segment.avg_logprob,
                           "no_speech_prob": segment.no_speech_prob,
                           "compression_ratio": segment.compression_ratio,
                           "words": [{"word": w.word, "start": w.start, "end": w.end,
                                      "probability": w.probability}
                                     for w in (segment.words or [])
                                     if math.isfinite(w.start) and math.isfinite(w.end) and w.end>w.start]})
        return {"segments": result, "text": " ".join(s["text"] for s in result),
                "language": info.language, "word_timestamps": True}


def main():
    if sys.argv[1:] != ["--serve"]:
        raise SystemExit("use --serve")
    # Keep the binary IPC stream clean even if a model library prints.
    output = os.fdopen(os.dup(sys.stdout.fileno()), "wb", buffering=0)
    os.dup2(sys.stderr.fileno(), sys.stdout.fileno())
    stream = sys.stdin.buffer
    while True:
        request = read_frame(stream)
        if request is None:
            break
        try:
            write_frame(output, {"ok": True, "result": transcribe(request)})
        except Exception as exc:
            print(f"CUDA ASR inference failed: {type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
            write_frame(output, {"ok": False, "error": "cuda_inference_failed"})


if __name__ == "__main__":
    main()
