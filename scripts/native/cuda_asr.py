#!/usr/bin/env python3
"""CUDA-only batched Whisper inference subprocess.

Rust owns task scheduling, GPU admission, durable checkpoints and storage.
This process keeps one CTranslate2 model resident and returns one bounded
window result per framed request. No HTTP listener, database or CPU fallback.
"""
from __future__ import annotations

import fcntl
import gc
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
import wave
from contextlib import contextmanager
from pathlib import Path

MAX_REQUEST = 256 * 1024
MAX_RESPONSE = 12 * 1024 * 1024
SAMPLE_RATE = 16000
MAX_WINDOW_SECONDS = 600
MAX_RETRY_REGIONS = 16
_MODEL = None
_BATCHED_MODEL = None
_KEY = None
_ADAPTIVE_BATCH_SIZE = 4
_ADAPTIVE_SUCCESS_STREAK = 0
_ADAPTIVE_PROFILE = None
_METRICS = {
    "last_latency_ms": 0,
    "last_audio_load_ms": 0, "last_vad_ms": 0, "last_gpu_wait_ms": 0,
    "last_model_load_ms": 0, "last_inference_ms": 0,
    "last_audio_seconds": 0.0,
    "last_batch_size": 0,
    "adaptive_batch_size": 4,
    "last_oom_retries": 0,
    "last_batch_checkpoint_hits": 0,
    "last_batch_checkpoint_writes": 0,
    "last_encoder_retry": {"batches": 0, "candidates": 0, "replacements": 0, "elapsed_ms": 0},
    "last_retry_regions": 0,
    "last_retry_segments": 0,
    "last_vad_segments": 0,
    "last_segments": 0,
    "last_language": None,
    "last_language_probability": None,
    "last_hallucination_silence_threshold": 2.0,
}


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


# Static peak envelopes are admission planning, not allocator-enforced quotas.
# They include resident model allocations even while a model is idle.
OVERLAP_BUDGET = {"asr": 6144, "demucs": 8192, "voxcpm": 12288, "reserve": 4096}


class GPUNotReady(RuntimeError):
    """Transient CUDA device or memory admission failure."""


def gpu_memory():
    try:
        rows = subprocess.check_output(
            ["nvidia-smi", "--query-gpu=memory.total,memory.free", "--format=csv,noheader,nounits"],
            text=True,
            timeout=5,
        ).splitlines()
    except subprocess.TimeoutExpired as exc:
        raise GPUNotReady("NVIDIA query timed out") from exc
    except subprocess.CalledProcessError as exc:
        if exc.returncode in (6, 9, 15):
            raise GPUNotReady(f"NVIDIA query failed with status {exc.returncode}") from exc
        raise
    if not rows:
        raise GPUNotReady("NVIDIA GPU not visible")
    if len(rows) != 1:
        raise RuntimeError("CUDA ASR requires a single physical GPU")
    total, free = map(int, rows[0].split(","))
    return total, free


def overlap_profile(request, model_path, frames):
    return (
        os.getenv("VIDEOROLL_CUDA_ASR_OVERLAP") == "1"
        and model_path.name == "large-v3"
        and request.get("compute_type", "float16") == "float16"
        and int(request.get("device_index", 0)) == 0
        and int(request.get("num_beams", 1)) == 1
        and frames <= 120 * SAMPLE_RATE
    )


@contextmanager
def gpu_admission(lock, shared, warm, priority=False):
    """Use the same global GPU fence as Demucs and VoxCPM2.

    Shared mode is restricted to the already-tested large-v3 FP16/beam-1
    profile. The sampled free-memory check is an additional gate, not a
    replacement for the cooperative lock or its static budget.
    """
    with lock.open("a") as gpu:
        fcntl.flock(gpu, fcntl.LOCK_SH if shared else fcntl.LOCK_EX)
        if not shared:
            yield "exclusive"
            return
        with (lock.parent / ".videoroll-cuda-asr-slot.lock").open("a") as lane:
            fcntl.flock(lane, fcntl.LOCK_EX)
            from contextlib import nullcontext
            from gpu_cooperative import bounded_admission_unit
            minimum = 6144 if warm else 10000
            # Do not keep a compute gate while waiting for VRAM. Check again
            # under the gate, not against a sample taken before a MOSS batch.
            # Cold allocation is exclusive: the old static overlap budget did
            # not cover MOSS 8B + tokenizer + a second model load.
            adaptive = os.getenv("VIDEOROLL_CUDA_ASR_ADAPTIVE") == "1"
            deadline = time.monotonic() + 120
            started = time.monotonic()
            while True:
                total, free = gpu_memory()
                if total < sum(OVERLAP_BUDGET.values()):
                    raise RuntimeError("CUDA overlap budget exceeds GPU capacity")
                if free >= minimum:
                    gate = (
                        bounded_admission_unit(lock.parent, warm=warm,
                                               priority=bool(priority), deadline=deadline)
                        if adaptive else nullcontext("parallel")
                    )
                    with gate as mode:
                        total, free = gpu_memory()
                        if total < sum(OVERLAP_BUDGET.values()):
                            raise RuntimeError("CUDA overlap device capacity changed")
                        if mode is not None and free >= minimum:
                            yield mode
                            return
                if time.monotonic() >= deadline:
                    raise GPUNotReady(
                        f"CUDA overlap memory admission timed out: "
                        f"free={free} MiB required={minimum} MiB warm={warm} "
                        f"wait={time.monotonic()-started:.1f}s"
                    )
                time.sleep(0.25)


def _finite(value):
    try:
        number = float(value)
    except (TypeError, ValueError):
        return None
    return number if math.isfinite(number) else None


class BatchJournal:
    """Durable first-pass CT2 batches in the Rust-owned window workspace."""
    MAX_BYTES = 32 * 1024 * 1024
    MAX_ENTRIES = 512

    def __init__(self, path, fingerprint):
        self.path = Path(path)
        self.fingerprint = fingerprint
        self.entries = {}
        self.hits = 0
        self.writes = 0
        self.enabled = True
        try:
            fd = os.open(self.path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
            with os.fdopen(fd, "rb") as stream:
                if os.fstat(stream.fileno()).st_size > self.MAX_BYTES:
                    return
                data = json.load(stream)
            if data.get("fingerprint") == fingerprint and isinstance(data.get("entries"), dict):
                self.entries = data["entries"]
        except (OSError, ValueError, AttributeError, TypeError):
            pass

    def key(self, features, tokenizer, metadata, options, timestamp):
        # The window fingerprint already binds the original PCM, model and
        # decoder settings. Use deterministic clip identity, not potentially
        # nondeterministic floating-point FFT bytes or numpy scalar repr.
        digest = hashlib.sha256(repr((features.shape, features.dtype.str, tokenizer.language,
                                     tokenizer.task, metadata, options, float(timestamp))).encode())
        return digest.hexdigest()

    def get(self, key):
        value = self.entries.get(key)
        if (isinstance(value, dict) and isinstance(value.get("rows"), list)
                and _finite(value.get("last_speech_timestamp")) is not None):
            self.hits += 1
            return value
        return None

    def put(self, key, rows, timestamp):
        if not self.enabled or len(self.entries) >= self.MAX_ENTRIES:
            return
        self.entries[key] = {"rows": rows, "last_speech_timestamp": timestamp}
        temp = None
        try:
            def native(value):
                return value.item()
            payload = json.dumps({"fingerprint": self.fingerprint, "entries": self.entries},
                                 ensure_ascii=False, allow_nan=False, default=native).encode()
            if len(payload) > self.MAX_BYTES:
                self.entries.pop(key, None)
                return
            with tempfile.NamedTemporaryFile(dir=self.path.parent, prefix=".asr-batch-",
                                             delete=False) as stream:
                temp = Path(stream.name)
                stream.write(payload)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temp, self.path)
            temp = None
            directory = os.open(self.path.parent, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(directory)
            finally:
                os.close(directory)
            self.writes += 1
        except (OSError, ValueError, TypeError, AttributeError) as exc:
            self.entries.pop(key, None)
            self.enabled = False
            print(f"CUDA batch journal disabled: {type(exc).__name__}", file=sys.stderr, flush=True)
        finally:
            if temp is not None:
                temp.unlink(missing_ok=True)


def _batch_journal(request, samples, model_path):
    if request.get("durable_batch_checkpoint") is not True:
        return None
    audio = Path(request["audio"]).resolve(strict=True)
    # The worker sends an opt-in only for its generated window WAV. Never
    # accept a separate caller-provided destination or a symlink.
    if Path(request["audio"]).is_symlink() or audio.name != Path(request["audio"]).name or audio.suffix != ".wav":
        return None
    identity = {k: v for k, v in request.items()
                if k not in ("audio", "gpu_burst", "batch_size", "auto_batch")}
    model = (model_path / "model.bin").stat()
    digest = hashlib.sha256(samples.tobytes())
    digest.update(json.dumps(identity, sort_keys=True).encode())
    digest.update(repr((model.st_dev, model.st_ino, model.st_size, model.st_mtime_ns)).encode())
    digest.update(b"cuda-batch-journal-v2")
    return BatchJournal(audio.with_suffix(".wav.cuda-batches.json"), digest.hexdigest())


def _make_batched_pipeline(model):
    from faster_whisper import BatchedInferencePipeline

    class JournaledPipeline(BatchedInferencePipeline):
        journal = None
        encoder_retry_beam = 0
        encoder_retry_stats = None
        shared_retry = False

        def generate_segment_batched(self, features, tokenizer, options):
            encoder, outputs = super().generate_segment_batched(features, tokenizer, options)
            if self.encoder_retry_beam <= options.beam_size:
                return encoder, outputs
            try:
                if self.shared_retry and gpu_memory()[1] < 8192:
                    return encoder, outputs
                return encoder, _retry_encoded_batch(self, encoder, outputs, tokenizer, options)
            except Exception as exc:
                # The first pass remains authoritative if optional GPU re-decode fails.
                print(f"CUDA encoded retry skipped: {type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
                return encoder, outputs

        def forward(self, features, tokenizer, chunks_metadata, options):
            if self.journal is None:
                return super().forward(features, tokenizer, chunks_metadata, options)
            key = self.journal.key(features, tokenizer, chunks_metadata, options,
                                   self.last_speech_timestamp)
            # Different effective retry policies cannot replay each other's output.
            key += f":beam{self.encoder_retry_beam}"
            cached = self.journal.get(key)
            if cached is not None:
                self.last_speech_timestamp = cached["last_speech_timestamp"]
                return cached["rows"]
            rows = super().forward(features, tokenizer, chunks_metadata, options)
            self.journal.put(key, rows, self.last_speech_timestamp)
            return rows

    return JournaledPipeline(model)



def _retry_encoded_batch(pipeline, encoder, outputs, tokenizer, options):
    """Re-decode suspect outputs from the existing GPU encoder storage.

    CT2 StorageView has no public batch slicing API. Re-decode the whole
    batch without re-encoding, then only replace individual suspect rows.
    This experimental mode uses exclusive GPU admission.
    """
    from faster_whisper.transcribe import get_compression_ratio

    def quality(row):
        text = tokenizer.decode(row["tokens"])
        return {**row, "text": text, "compression_ratio": get_compression_ratio(text)}
    before = [quality(row) for row in outputs]
    suspects = [i for i, row in enumerate(before) if is_low_confidence(row)]
    if not suspects:
        return outputs
    stats = pipeline.encoder_retry_stats
    stats["batches"] += 1
    stats["candidates"] += len(suspects)
    started = time.perf_counter()
    model = pipeline.model
    prompt = model.get_prompt(tokenizer,
                              previous_tokens=tokenizer.encode(options.initial_prompt) if options.initial_prompt else [],
                              without_timestamps=options.without_timestamps,
                              hotwords=options.hotwords)
    prompts = [prompt.copy() for _ in outputs]
    if options.multilingual:
        index = prompt.index(tokenizer.language)
        for i, languages in enumerate(model.model.detect_language(encoder)):
            prompts[i][index] = tokenizer.tokenizer.token_to_id(languages[0][0])
    max_length = model.max_length if options.max_new_tokens is None else len(prompt) + options.max_new_tokens
    decoded = model.model.generate(
        encoder, prompts, beam_size=pipeline.encoder_retry_beam,
        patience=options.patience, length_penalty=options.length_penalty,
        max_length=max_length, suppress_blank=options.suppress_blank,
        suppress_tokens=options.suppress_tokens, return_scores=True,
        return_no_speech_prob=True, sampling_temperature=0.0,
        repetition_penalty=options.repetition_penalty,
        no_repeat_ngram_size=options.no_repeat_ngram_size,
    )
    if len(decoded) != len(outputs):
        raise RuntimeError("encoded retry result count mismatch")
    result = list(outputs)
    for i in suspects:
        candidate = decoded[i]
        tokens = candidate.sequences_ids[0]
        length = len(tokens)
        if not length:
            continue
        replacement = {"tokens": tokens, "avg_logprob": candidate.scores[0] *
                       (length ** options.length_penalty) / (length + 1),
                       "no_speech_prob": candidate.no_speech_prob}
        after = quality(replacement)
        if (after["text"].strip()
                and len(after["text"].strip()) >= 0.65 * len(before[i]["text"].strip())
                and _quality_score([after]) > _quality_score([before[i]]) + 0.1):
            result[i] = replacement
            stats["replacements"] += 1
    stats["elapsed_ms"] += round((time.perf_counter() - started) * 1000)
    return result


def _batch_limit(free_mib):
    # Leave headroom for concurrent Demucs/VoxCPM2 allocations. Eight is
    # reachable only when the sampled device has at least 12 GiB free.
    if free_mib >= 12288:
        return 8
    if free_mib >= 8192:
        return 4
    return 2


def _normal_batch_size(value):
    try:
        value = int(value)
    except (TypeError, ValueError):
        value = 4
    return min((1, 2, 4, 8), key=lambda item: abs(item - value))


def choose_batch_size(request, free_mib):
    requested = _normal_batch_size(request.get("batch_size", 4))
    if request.get("auto_batch", True):
        requested = _ADAPTIVE_BATCH_SIZE
    return min(requested, _batch_limit(free_mib))


def _next_lower_batch_size(value):
    if value >= 8:
        return 4
    if value >= 4:
        return 2
    if value >= 2:
        return 1
    return 0


def _record_batch_success(actual, request, limit):
    global _ADAPTIVE_BATCH_SIZE, _ADAPTIVE_SUCCESS_STREAK
    if not request.get("auto_batch", True):
        return
    if actual != _ADAPTIVE_BATCH_SIZE or actual >= limit:
        return
    _ADAPTIVE_SUCCESS_STREAK += 1
    if _ADAPTIVE_SUCCESS_STREAK >= 3 and _ADAPTIVE_BATCH_SIZE < 8:
        _ADAPTIVE_BATCH_SIZE = min(8, _ADAPTIVE_BATCH_SIZE * 2)
        _ADAPTIVE_SUCCESS_STREAK = 0


def _record_batch_oom(actual, request):
    global _ADAPTIVE_BATCH_SIZE, _ADAPTIVE_SUCCESS_STREAK
    if request.get("auto_batch", True):
        _ADAPTIVE_BATCH_SIZE = max(1, min(_ADAPTIVE_BATCH_SIZE, actual) // 2)
        _ADAPTIVE_SUCCESS_STREAK = 0


def _is_cuda_oom(error):
    message = str(error).lower()
    return any(
        marker in message
        for marker in (
            "out of memory",
            "cuda_error_out_of_memory",
            "cublas_status_alloc_failed",
            "cudnn_status_alloc_failed",
            "cuda allocation",
        )
    )


def merge_intervals(intervals, max_gap=0.5, limit=MAX_RETRY_REGIONS):
    rows = sorted(
        (max(0.0, float(start)), max(0.0, float(end)))
        for start, end in intervals
        if _finite(start) is not None and _finite(end) is not None and float(end) > float(start)
    )
    merged = []
    for start, end in rows:
        if merged and start <= merged[-1][1] + max_gap:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((start, end))
    if len(merged) > limit:
        merged = sorted(merged, key=lambda row: row[1] - row[0], reverse=True)[:limit]
        merged.sort()
    return merged


def is_low_confidence(segment):
    logprob = _finite(segment.get("avg_logprob"))
    no_speech = _finite(segment.get("no_speech_prob"))
    compression = _finite(segment.get("compression_ratio"))
    if logprob is None:
        return False
    return (
        logprob <= -1.45
        or (
            logprob < -0.95
            and (
                (no_speech is not None and no_speech >= 0.5)
                or (compression is not None and compression >= 2.4)
            )
        )
    )


def _quality_score(rows):
    if not rows:
        return -100.0
    logs = [_finite(row.get("avg_logprob")) for row in rows]
    logs = [value for value in logs if value is not None]
    if not logs:
        return -10.0
    silence = [_finite(row.get("no_speech_prob")) for row in rows]
    silence = [value for value in silence if value is not None]
    ratios = [_finite(row.get("compression_ratio")) for row in rows]
    ratios = [value for value in ratios if value is not None]
    score = sum(logs) / len(logs)
    if silence:
        score -= max(0.0, sum(silence) / len(silence) - 0.35) * 1.5
    if ratios:
        score -= max(0.0, sum(ratios) / len(ratios) - 2.4) * 0.15
    return score


def _segment_dict(segment):
    start = _finite(segment.start)
    end = _finite(segment.end)
    text = str(segment.text or "").strip()
    if start is None or end is None or end <= start or not text:
        return None
    words = []
    for word in segment.words or []:
        word_start = _finite(word.start)
        word_end = _finite(word.end)
        word_text = str(word.word or "")
        if word_start is None or word_end is None or word_end <= word_start or not word_text.strip():
            continue
        words.append(
            {
                "word": word_text,
                "start": word_start,
                "end": word_end,
                "probability": _finite(word.probability),
            }
        )
    return {
        "start": start,
        "end": end,
        "text": text,
        "avg_logprob": _finite(segment.avg_logprob),
        "no_speech_prob": _finite(segment.no_speech_prob),
        "compression_ratio": _finite(segment.compression_ratio),
        "words": words,
    }


def _load_audio(path):
    audio = Path(path).resolve(strict=True)
    if not audio.is_file():
        raise ValueError("invalid audio")
    import numpy as np

    with wave.open(str(audio), "rb") as wav:
        if (
            wav.getnchannels(),
            wav.getsampwidth(),
            wav.getframerate(),
            wav.getcomptype(),
        ) != (1, 2, SAMPLE_RATE, "NONE"):
            raise ValueError("expected mono 16 kHz PCM16 WAV")
        frames = wav.getnframes()
        if not 0 < frames <= SAMPLE_RATE * MAX_WINDOW_SECONDS:
            raise ValueError("audio window outside supported duration")
        samples = (
            np.frombuffer(wav.readframes(frames), dtype="<i2").astype(np.float32)
            / 32768.0
        )
        if len(samples) != frames:
            raise ValueError("truncated PCM window")
    return samples


def _speech_clips(samples, request):
    from faster_whisper.vad import VadOptions, get_speech_timestamps

    duration = len(samples) / SAMPLE_RATE
    if not request.get("vad_enabled", True):
        spans = [{"start": 0, "end": len(samples)}]
    else:
        options = VadOptions(
            threshold=float(request.get("vad_threshold", 0.5)),
            min_speech_duration_ms=int(request.get("vad_min_speech_duration_ms", 0)),
            max_speech_duration_s=28.0,
            min_silence_duration_ms=int(request.get("vad_min_silence_duration_ms", 400)),
            speech_pad_ms=int(request.get("vad_speech_pad_ms", 400)),
        )
        spans = get_speech_timestamps(samples, options)

    clips = []
    speech_samples = 0
    max_samples = 29 * SAMPLE_RATE
    for span in spans:
        start = max(0, min(len(samples), int(span["start"])))
        end = max(0, min(len(samples), int(span["end"])))
        if end <= start:
            continue
        speech_samples += end - start
        cursor = start
        while cursor < end:
            clip_end = min(end, cursor + max_samples)
            clips.append({"start": cursor / SAMPLE_RATE, "end": clip_end / SAMPLE_RATE})
            cursor = clip_end
    return clips, min(duration, speech_samples / SAMPLE_RATE)


def _run_batched(
    samples,
    clips,
    language,
    batch_size,
    beam_size,
    initial_prompt,
    hotwords,
    language_detection_threshold,
    language_detection_segments,
    log_prob_threshold=-1.0,
    no_speech_threshold=0.6,
    compression_ratio_threshold=2.4,
    chunk_length=30,
    journal=None,
    multilingual=False,
    repetition_penalty=1.0,
    no_repeat_ngram_size=0,
    encoder_retry_beam=0,
):
    _BATCHED_MODEL.journal = journal
    _BATCHED_MODEL.encoder_retry_beam = encoder_retry_beam
    _BATCHED_MODEL.encoder_retry_stats = {"batches": 0, "candidates": 0, "replacements": 0, "elapsed_ms": 0}
    _BATCHED_MODEL.last_speech_timestamp = 0.0
    try:
        return _decode_batched(samples, clips, language, batch_size, beam_size, initial_prompt, hotwords,
                               language_detection_threshold, language_detection_segments, log_prob_threshold,
                               no_speech_threshold, compression_ratio_threshold, chunk_length,
                               multilingual, repetition_penalty, no_repeat_ngram_size)
    finally:
        _BATCHED_MODEL.journal = None
        _BATCHED_MODEL.encoder_retry_beam = 0
        _BATCHED_MODEL.last_speech_timestamp = 0.0


def _decode_batched(samples, clips, language, batch_size, beam_size, initial_prompt, hotwords,
                    language_detection_threshold, language_detection_segments, log_prob_threshold,
                    no_speech_threshold, compression_ratio_threshold, chunk_length,
                    multilingual, repetition_penalty, no_repeat_ngram_size):
    segments, info = _BATCHED_MODEL.transcribe(
        samples,
        language=language,
        beam_size=beam_size,
        best_of=max(1, beam_size),
        multilingual=multilingual,
        repetition_penalty=repetition_penalty,
        no_repeat_ngram_size=no_repeat_ngram_size,
        temperature=0.0,
        word_timestamps=True,
        without_timestamps=False,
        condition_on_previous_text=False,
        vad_filter=False,
        clip_timestamps=clips,
        batch_size=batch_size,
        initial_prompt=initial_prompt or None,
        hotwords=hotwords or None,
        language_detection_threshold=language_detection_threshold,
        language_detection_segments=language_detection_segments,
        log_prob_threshold=log_prob_threshold,
        no_speech_threshold=no_speech_threshold,
        compression_ratio_threshold=compression_ratio_threshold,
        chunk_length=chunk_length,
        # Whisper's 448-token budget includes the prompt. Let CT2 enforce it.
        max_new_tokens=None,
    )
    return list(segments), info


def _retry_low_confidence(samples, first_segments, language, batch_size, request):
    """Use WhisperModel's real sequential CUDA fallback, not the batched shim."""
    if not request.get("retry_low_confidence", True):
        return first_segments, 0, 0

    duration = len(samples) / SAMPLE_RATE
    ordered = sorted(first_segments, key=lambda row: (row.start, row.end))
    groups = []
    pending = []
    for row in ordered:
        if is_low_confidence(_segment_dict(row) or {}):
            pending.append(row)
        elif pending:
            groups.append(pending)
            pending = []
    if pending:
        groups.append(pending)
    if not groups:
        return first_segments, 0, 0

    # Retry only suspect groups; never remove a trusted neighbor. The native
    # long-audio decoder accepts multi-window clips, unlike the batched path.
    groups = sorted(groups, key=lambda g: g[-1].end - g[0].start, reverse=True)[:MAX_RETRY_REGIONS]
    groups.sort(key=lambda g: g[0].start)
    current = list(ordered)
    retry_count = 0
    for group in groups:
        old_ids = {id(row) for row in group}
        start = max(0.0, min(row.start for row in group))
        end = min(duration, max(row.end for row in group))
        if end <= start:
            continue
        trusted = [row for row in current if id(row) not in old_ids]
        if any(row.start < end and row.end > start for row in trusted):
            continue
        retry_beam = max(2, min(5, int(request.get("retry_beam_size", 3))))
        segments, _ = _MODEL.transcribe(
            samples, language=language, beam_size=retry_beam,
            best_of=retry_beam, temperature=[0.0, 0.2, 0.4, 0.6],
            multilingual=bool(request.get("multilingual", False)) and request.get("language", "auto") in ("", "auto", None),
            repetition_penalty=float(request.get("repetition_penalty", 1.0)),
            no_repeat_ngram_size=int(request.get("no_repeat_ngram_size", 0)),
            word_timestamps=True, without_timestamps=False,
            condition_on_previous_text=False, vad_filter=False,
            clip_timestamps=[start, end],
            initial_prompt=str(request.get("initial_prompt", ""))[:1000] or None,
            hotwords=str(request.get("hotwords", ""))[:500] or None,
            log_prob_threshold=-1.0, no_speech_threshold=0.6,
            compression_ratio_threshold=2.4,
            hallucination_silence_threshold=float(request.get("hallucination_silence_threshold", 2.0)),
        )
        new = [row for row in segments if _segment_dict(row) is not None
               and row.start >= start - 0.02 and row.end <= end + 0.02
               and not any(row.start < t.end and row.end > t.start for t in trusted)]
        retry_count += len(new)
        if not new:
            continue
        # Require coverage of EVERY original suspect segment, not just the
        # group as a whole; a high-score partial transcript must not replace it.
        if any(not any(min(old.end, n.end) - max(old.start, n.start)
                       >= 0.5 * (old.end - old.start) for n in new)
               for old in group):
            continue
        if sum(len(row.text.strip()) for row in new) < 0.65 * sum(len(row.text.strip()) for row in group):
            continue
        if _quality_score([_segment_dict(row) for row in new]) <= _quality_score([_segment_dict(row) for row in group]):
            continue
        current = [row for row in current if id(row) not in old_ids] + new

    current.sort(key=lambda row: (float(row.start), float(row.end)))
    return current, len(groups), retry_count



def runtime_status():
    result = {
        "available": True,
        "resident": _MODEL is not None,
        "loaded": _MODEL is not None,
        **_METRICS,
    }
    if _MODEL is None:
        return result
    model = _MODEL.model
    result["loaded"] = bool(model.model_is_loaded)
    result["model"] = Path(_KEY[0]).name if _KEY else None
    if not result["loaded"]:
        result.update({"device": "cuda", "compute_type": _KEY[2] if _KEY else None,
                       "active_batches": 0, "queued_batches": 0})
        return result
    try:
        result.update(
            {
                "device": str(model.device),
                "compute_type": str(model.compute_type),
                "active_batches": int(model.num_active_batches),
                "queued_batches": int(model.num_queued_batches),
                "workers": int(model.num_workers),
            }
        )
    except Exception:
        result.update({"active_batches": None, "queued_batches": None})
    return result


def unload_idle_model():
    """Release GPU weights but retain the CT2 process/CPU cache for reload."""
    if _MODEL is None or not _MODEL.model.model_is_loaded:
        return runtime_status()
    lock = Path(os.environ["VIDEOROLL_CUDA_ASR_GPU_LOCK"])
    with lock.open("a") as gpu:
        try:
            fcntl.flock(gpu, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return {**runtime_status(), "unload_deferred": True}
        if _MODEL.model.num_active_batches or _MODEL.model.num_queued_batches:
            return {**runtime_status(), "unload_deferred": True}
        _MODEL.model.unload_model(to_cpu=True)
    return runtime_status()


def transcribe(request):
    global _MODEL, _BATCHED_MODEL, _KEY, _METRICS
    global _ADAPTIVE_BATCH_SIZE, _ADAPTIVE_SUCCESS_STREAK, _ADAPTIVE_PROFILE
    if request.get("kind") != "asr" or request.get("engine") != "cuda-whisper":
        raise ValueError("unsupported request")

    root = Path(os.environ["VIDEOROLL_CUDA_ASR_MODEL_ROOT"]).resolve(strict=True)
    model_path = Path(request["model_path"]).resolve(strict=True)
    if (
        model_path == root
        or not model_path.is_relative_to(root)
        or not (model_path / "model.bin").is_file()
        or not (model_path / "config.json").is_file()
    ):
        raise ValueError("invalid CTranslate2 model")

    started = time.perf_counter()
    samples = _load_audio(request["audio"])
    audio_load_ms = round((time.perf_counter() - started) * 1000)
    frames = len(samples)
    index = int(request.get("device_index", 0))
    precision = request.get("compute_type", "float16")
    if index < 0 or index > 31 or precision not in ("float16", "int8_float16"):
        raise ValueError("invalid CUDA device or precision")
    beams = max(1, min(8, int(request.get("num_beams", 1))))
    language = request.get("language", "auto")
    language = None if language in ("", "auto", None) else language
    initial_prompt = str(request.get("initial_prompt", ""))[:1000].strip()
    hotwords = str(request.get("hotwords", ""))[:500].strip()
    language_threshold = min(
        0.99, max(0.1, float(request.get("language_detection_threshold", 0.5)))
    )
    language_segments = max(
        1, min(10, int(request.get("language_detection_segments", 3)))
    )
    hallucination_threshold = _finite(request.get("hallucination_silence_threshold", 2.0))
    if hallucination_threshold is None:
        hallucination_threshold = 2.0
    if not 0.5 <= hallucination_threshold <= 5.0:
        raise ValueError("invalid hallucination silence threshold")
    repetition_penalty = float(request.get("repetition_penalty", 1.0))
    no_repeat_ngram_size = int(request.get("no_repeat_ngram_size", 0))
    if not 1.0 <= repetition_penalty <= 1.5 or not 0 <= no_repeat_ngram_size <= 10:
        raise ValueError("invalid CUDA repetition settings")
    key = (str(model_path), index, precision)
    profile = (_normal_batch_size(request.get("batch_size", 4)), bool(request.get("auto_batch", True)))
    if profile != _ADAPTIVE_PROFILE:
        _ADAPTIVE_BATCH_SIZE = profile[0]
        _ADAPTIVE_SUCCESS_STREAK = 0
        _ADAPTIVE_PROFILE = profile

    vad_started = time.perf_counter()
    clips, speech_seconds = _speech_clips(samples, request)
    vad_ms = round((time.perf_counter() - vad_started) * 1000)
    if not clips:
        elapsed_ms = int((time.perf_counter() - started) * 1000)
        _METRICS = {
            **_METRICS,
            "last_latency_ms": elapsed_ms,
            "last_gpu_wait_ms": 0, "last_model_load_ms": 0, "last_inference_ms": 0,
            "last_audio_load_ms": audio_load_ms, "last_vad_ms": vad_ms,
            "last_audio_seconds": frames / SAMPLE_RATE,
            "last_batch_size": 0,
            "adaptive_batch_size": _ADAPTIVE_BATCH_SIZE,
            "last_oom_retries": 0,
            "last_batch_checkpoint_hits": 0,
            "last_batch_checkpoint_writes": 0,
            "last_encoder_retry": {"batches": 0, "candidates": 0, "replacements": 0, "elapsed_ms": 0},
            "last_retry_regions": 0,
            "last_retry_segments": 0,
            "last_vad_segments": 0,
            "last_segments": 0,
            "last_language": language,
            "last_language_probability": 1.0 if language else None,
            "last_hallucination_silence_threshold": hallucination_threshold,
        }
        return {
            "segments": [],
            "text": "",
            "language": language,
            "language_probability": 1.0 if language else None,
            "word_timestamps": True,
            "gpu_admission": "no_speech",
            "diagnostics": {
                "raw_segments": 0,
                "final_segments": 0,
                "invalid_segments": 0,
                "retry_regions": 0,
                "retry_segments": 0,
                "vad_segments": 0,
                "vad_speech_seconds": 0.0,
                "duration_seconds": frames / SAMPLE_RATE,
                "batch_size": 0,
                "oom_retries": 0,
                "elapsed_ms": elapsed_ms,
                "audio_load_ms": audio_load_ms, "vad_ms": vad_ms,
                "gpu_wait_ms": 0, "model_load_ms": 0, "inference_ms": 0,
                "hallucination_silence_threshold": hallucination_threshold,
                "chunk_length_seconds": 30,
            },
        }

    # Check device readiness before waiting for the GPU fence; check again
    # under admission via gpu_memory(), because readiness can change.
    gpu_memory()
    # The legacy and phased YouDub runners obey this same global GPU fence.
    lock = Path(os.environ["VIDEOROLL_CUDA_ASR_GPU_LOCK"])
    shared = overlap_profile(request, model_path, frames)
    admission_started = time.perf_counter()
    warm = _KEY == key and _MODEL is not None and bool(_MODEL.model.model_is_loaded)
    with gpu_admission(
        lock, shared, warm, request.get("gpu_burst") is True
    ) as admission:
        gpu_wait_ms = round((time.perf_counter() - admission_started) * 1000)
        load_started = time.perf_counter()
        # Exclusive admission may have waited for another process; recheck
        # before calling the CUDA runtime, including on warm model reuse.
        total, free = gpu_memory()
        import ctranslate2
        from faster_whisper import BatchedInferencePipeline, WhisperModel

        device_count = ctranslate2.get_cuda_device_count()
        if device_count == 0:
            raise GPUNotReady("CUDA device unavailable")
        if index >= device_count:
            raise RuntimeError("CUDA device index unavailable")
        if precision not in ctranslate2.get_supported_compute_types("cuda", index):
            raise RuntimeError("CUDA precision unavailable")

        if _KEY != key:
            if index != 0:
                raise RuntimeError("CUDA ASR v2 requires one visible physical GPU")
            if free < 10000:
                raise GPUNotReady("CUDA ASR insufficient free VRAM for model load")
            _MODEL = None
            _BATCHED_MODEL = None
            _KEY = None
            _MODEL = WhisperModel(
                str(model_path),
                device="cuda",
                device_index=index,
                compute_type=precision,
                cpu_threads=4,
                num_workers=1,
                max_queued_batches=2,
                local_files_only=True,
            )
            _BATCHED_MODEL = _make_batched_pipeline(_MODEL)
            _KEY = key
        elif not warm:
            if free < 10000:
                raise GPUNotReady("CUDA ASR insufficient free VRAM for model reload")
            _MODEL.model.load_model(keep_cache=True)

        model_load_ms = round((time.perf_counter() - load_started) * 1000)
        inference_started = time.perf_counter()
        total_mib, free_mib = gpu_memory()
        limit = _batch_limit(free_mib)
        # Bound beam-3 re-decode memory on the shared 6 GiB ASR envelope.
        if shared and request.get("encoder_retry_enabled", False):
            limit = min(limit, 4)
        if admission == "parallel_fallback":
            limit = min(limit, 4)
        batch_size = choose_batch_size(request, free_mib)
        batch_size = min(batch_size, limit)
        oom_retries = 0
        _BATCHED_MODEL.shared_retry = shared
        journal = _batch_journal(request, samples, model_path)
        while True:
            try:
                segments, info = _run_batched(
                    samples,
                    clips,
                    language,
                    batch_size,
                    beams,
                    initial_prompt,
                    hotwords,
                    language_threshold,
                    language_segments,
                    chunk_length=30,
                    journal=journal,
                    multilingual=bool(request.get("multilingual", False)) and language is None,
                    repetition_penalty=repetition_penalty,
                    no_repeat_ngram_size=no_repeat_ngram_size,
                    encoder_retry_beam=max(2, min(3 if shared else 5, int(request.get("retry_beam_size", 3))))
                    if request.get("encoder_retry_enabled", False) and (not shared or free_mib >= 8192) else 0,
                )
                _record_batch_success(batch_size, request, limit)
                break
            except Exception as exc:
                if not request.get("auto_batch", True) or not _is_cuda_oom(exc):
                    raise
                lower = _next_lower_batch_size(batch_size)
                if lower <= 0:
                    raise
                _record_batch_oom(batch_size, request)
                oom_retries += 1
                print(
                    f"CUDA ASR batch OOM; retrying with batch_size={lower}",
                    file=sys.stderr,
                    flush=True,
                )
                batch_size = lower
                gc.collect()
                time.sleep(0.2)

        raw_segment_count = len(segments)
        retry_regions = 0
        retry_segment_count = 0
        try:
            # Native retries are also optional and must respect shared headroom.
            if shared and gpu_memory()[1] < 8192:
                retry_request = {**request, "retry_low_confidence": False}
            else:
                retry_request = request
            segments, retry_regions, retry_segment_count = _retry_low_confidence(
                samples, segments, info.language, batch_size,
                {**retry_request, "retry_beam_size": min(3, int(request.get("retry_beam_size", 3)))} if shared else retry_request
            )
        except Exception as exc:
            # The first-pass transcript remains authoritative if the optional
            # quality retry fails; do not turn a usable ASR result into failure.
            print(
                f"CUDA ASR confidence retry skipped: {type(exc).__name__}: {exc}",
                file=sys.stderr,
                flush=True,
            )

        result = []
        invalid_segments = 0
        for segment in segments:
            row = _segment_dict(segment)
            if row is None:
                invalid_segments += 1
                continue
            result.append(row)

        result.sort(key=lambda row: (row["start"], row["end"]))
        text = " ".join(row["text"] for row in result)
        elapsed_ms = int((time.perf_counter() - started) * 1000)
        word_segments = sum(bool(row["words"]) for row in result)
        diagnostics = {
            "raw_segments": raw_segment_count,
            "final_segments": len(result),
            "invalid_segments": invalid_segments,
            "low_confidence_segments": sum(
                is_low_confidence(_segment_dict(segment) or {})
                for segment in segments
            ),
            "retry_regions": retry_regions,
            "retry_segments": retry_segment_count,
            "vad_segments": len(clips),
            "vad_speech_seconds": round(speech_seconds, 3),
            "duration_seconds": round(frames / SAMPLE_RATE, 3),
            "batch_size": batch_size,
            "auto_batch": bool(request.get("auto_batch", True)),
            "oom_retries": oom_retries,
            "batch_checkpoint_hits": journal.hits if journal else 0,
            "batch_checkpoint_writes": journal.writes if journal else 0,
            "encoder_retry": _BATCHED_MODEL.encoder_retry_stats,
            "word_timestamp_coverage": (
                round(word_segments / len(result), 4) if result else 0.0
            ),
            "elapsed_ms": elapsed_ms,
            "audio_load_ms": audio_load_ms, "vad_ms": vad_ms,
            "gpu_wait_ms": gpu_wait_ms, "model_load_ms": model_load_ms,
            "inference_ms": round((time.perf_counter() - inference_started) * 1000),
            "hallucination_silence_threshold": hallucination_threshold,
            "chunk_length_seconds": 30,
            "rtf": round(elapsed_ms / 1000.0 / max(frames / SAMPLE_RATE, 0.001), 4),
        }
        _METRICS = {
            **_METRICS,
            "last_latency_ms": elapsed_ms,
            "last_gpu_wait_ms": gpu_wait_ms, "last_model_load_ms": model_load_ms,
            "last_inference_ms": diagnostics["inference_ms"],
            "last_audio_load_ms": audio_load_ms, "last_vad_ms": vad_ms,
            "last_audio_seconds": round(frames / SAMPLE_RATE, 3),
            "last_batch_size": batch_size,
            "adaptive_batch_size": _ADAPTIVE_BATCH_SIZE,
            "last_oom_retries": oom_retries,
            "last_batch_checkpoint_hits": journal.hits if journal else 0,
            "last_batch_checkpoint_writes": journal.writes if journal else 0,
            "last_encoder_retry": _BATCHED_MODEL.encoder_retry_stats,
            "last_retry_regions": retry_regions,
            "last_retry_segments": retry_segment_count,
            "last_vad_segments": len(clips),
            "last_segments": len(result),
            "last_language": info.language,
            "last_language_probability": _finite(info.language_probability),
            "last_hallucination_silence_threshold": hallucination_threshold,
        }
        return {
            "segments": result,
            "text": text,
            "language": info.language,
            "language_probability": _finite(info.language_probability),
            "word_timestamps": True,
            "gpu_admission": admission,
            "diagnostics": diagnostics,
        }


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
            if request.get("kind") == "status":
                result = runtime_status()
            elif request.get("kind") == "unload":
                result = unload_idle_model()
            else:
                result = transcribe(request)
            write_frame(output, {"ok": True, "result": result})
        except Exception as exc:
            print(
                f"CUDA ASR inference failed: {type(exc).__name__}: {exc}",
                file=sys.stderr,
                flush=True,
            )
            write_frame(output, {"ok": False, "error": (
                "cuda_gpu_not_ready" if isinstance(exc, GPUNotReady) else "cuda_inference_failed"
            )})


if __name__ == "__main__":
    main()
