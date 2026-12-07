from __future__ import annotations

import hashlib
import json
import os
import tempfile
from concurrent.futures import ThreadPoolExecutor
from importlib.metadata import version, PackageNotFoundError
from pathlib import Path

import numpy as np
import soundfile as sf
from pydub import AudioSegment

from ..audio_mode import is_original_audio

BASE_FACTOR_MIN = 0.8
BASE_FACTOR_MAX = 1.2
BASE_FACTOR_SAFETY = 0.99
LOCAL_FACTOR_MIN = 0.9
LOCAL_FACTOR_MAX = 1.1
SPEED_NOOP_EPSILON = 1e-2


def split_audio_by_translation(vocals_file: Path, translation_file: Path, session: Path) -> Path:
    output_dir = session / "segments" / "vocals"
    output_dir.mkdir(parents=True, exist_ok=True)
    data = json.loads(translation_file.read_text(encoding="utf-8"))
    audio = AudioSegment.from_file(vocals_file)

    for index, item in enumerate(data["translation"], start=1):
        output_file = output_dir / f"{index:04d}.wav"
        if output_file.exists():
            continue
        start = max(0, int(item["start_time"]) - 80)
        end = min(len(audio), int(item["end_time"]) + 160)
        audio[start:end].export(output_file, format="wav")

    return output_dir


def _audio_duration(file: Path) -> tuple[float, int]:
    info = sf.info(file)
    if info.samplerate <= 0 or info.frames <= 0:
        raise ValueError(f"Invalid audio segment: {file}")
    return info.frames / info.samplerate, info.samplerate


def _load_audio(file: Path) -> tuple[np.ndarray, int]:
    import librosa

    return librosa.load(str(file), sr=None)


def _resample(y: np.ndarray, source_rate: int, target_rate: int) -> np.ndarray:
    if source_rate == target_rate:
        return y
    import librosa

    return librosa.resample(y, orig_sr=source_rate, target_sr=target_rate)


MIN_INTER_SENTENCE_GAP_MS = 50
MAX_CUMULATIVE_DRIFT_MS = 500


def _base_speed_factor(translation: list[dict], tts_files: list[Path]) -> float:
    cur_total = 0.0
    des_total = 0.0
    for index, (segment, tts_file) in enumerate(zip(translation, tts_files)):
        if is_original_audio(segment):
            continue
        duration, _ = _audio_duration(tts_file)
        start_ms = max(0.0, float(segment["start_time"]))
        end_ms = max(start_ms, float(segment["end_time"]))
        if index + 1 < len(translation):
            next_start_ms = float(translation[index + 1]["start_time"])
            if next_start_ms > start_ms:
                end_ms = min(end_ms, next_start_ms)
        cur_total += duration
        des_total += max(0.0, (end_ms - start_ms) / 1000.0)
    if cur_total <= 0:
        return 1.0
    factor = des_total / cur_total * BASE_FACTOR_SAFETY
    return max(min(factor, BASE_FACTOR_MAX), BASE_FACTOR_MIN)


def _alignment_target_end_ms(
    translation: list[dict],
    index: int,
    duration: float,
    base: float,
    real_start_ms: float | None = None,
) -> float:
    """Use inter-sentence gaps first and cap accumulated start drift at 500 ms."""
    segment = translation[index]
    start_ms = max(0.0, float(segment["start_time"]))
    end_ms = max(start_ms, float(segment["end_time"]))
    if is_original_audio(segment):
        return end_ms
    if index + 1 >= len(translation):
        # A delayed final cue gets the same amount of tail room as its current
        # start offset; an on-time final cue does not lengthen the video.
        drift_ms = max(0.0, float(real_start_ms or start_ms) - start_ms)
        return end_ms + min(MAX_CUMULATIVE_DRIFT_MS, drift_ms)

    next_start_ms = float(translation[index + 1]["start_time"])
    if next_start_ms <= start_ms:
        raise ValueError(
            f"Non-monotonic subtitle timeline at segment {index + 1}: "
            f"next start {next_start_ms} ms is not after {start_ms} ms"
        )

    # Keep the global/base speed target where possible. Existing sentence gaps
    # are consumed before allowing the next cue to move; the absolute end cap
    # prevents repeated overruns from accumulating across a long video.
    natural_end_ms = start_ms + max(0.0, duration * base) * 1000.0
    max_end_ms = next_start_ms + MAX_CUMULATIVE_DRIFT_MS
    if next_start_ms > end_ms:
        max_end_ms -= MIN_INTER_SENTENCE_GAP_MS
    return min(max(end_ms, natural_end_ms), max_end_ms)


def _stretch_segment(audio_file: Path, ratio: float, target_sec: float, cache_dir: Path) -> tuple[np.ndarray, int]:
    import librosa

    if abs(ratio - 1.0) < SPEED_NOOP_EPSILON:
        y, sr = librosa.load(str(audio_file), sr=None)
        return y, sr
    from audiostretchy.stretch import stretch_audio

    out_path = cache_dir / audio_file.name
    stretch_audio(str(audio_file), str(out_path), ratio=ratio)
    y, sr = librosa.load(str(out_path), sr=None)
    return y[: int(target_sec * sr)], sr


def _local_factor(current_sec: float, base: float, desired_sec: float) -> float:
    first = current_sec * base
    if first <= 1e-3:
        return 1.0
    return max(min(desired_sec / first, LOCAL_FACTOR_MAX), LOCAL_FACTOR_MIN)


def _silence(seconds: float, sample_rate: int) -> np.ndarray:
    return np.zeros(int(seconds * sample_rate), dtype=np.float32)


def _digest(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def _sync(path: Path) -> None:
    with path.open("rb") as f:
        os.fsync(f.fileno())


def _sync_dir(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _version(package: str) -> str:
    try:
        return version(package)
    except PackageNotFoundError:
        return "unavailable"


def _alignment_workers() -> int:
    try:
        return max(1, min(8, int(os.getenv("VIDEOROLL_ALIGNMENT_WORKERS", "4"))))
    except ValueError:
        return 4


def _request(
    segment, duration, base, real_start_ms, sample_rate, target_end_ms=None
):
    end_ms = float(
        segment["end_time"] if target_end_ms is None else target_end_ms
    )
    desired_sec = max(0.0, (end_ms - float(real_start_ms)) / 1000.0)
    if is_original_audio(segment):
        return (
            "original",
            max(0, int(round(duration * sample_rate))),
            None,
        )
    speed = base * _local_factor(duration, base, desired_sec)
    return ("tts", speed, desired_sec)


def _cached_segment(path, source_hash, request, sample_rate, cache_dir, signature):
    # Exact parameters, not an approximate ratio. A speculative result can be
    # reused only when the real timeline produces the identical request.
    identity = [signature, source_hash, request, sample_rate]
    key = hashlib.sha256(json.dumps(identity, separators=(",", ":")).encode()).hexdigest()
    wav = cache_dir / f"{path.stem}-{key}.wav"
    receipt = wav.with_suffix(".json")
    try:
        record = json.loads(receipt.read_text(encoding="utf-8"))
        if record["key"] == key and _digest(wav) == record["sha256"]:
            y, rate = sf.read(wav, dtype="float32")
            if rate == sample_rate and y.ndim == 1 and len(y) == record["frames"] and np.isfinite(y).all():
                return y, True
    except (OSError, ValueError, RuntimeError, KeyError, TypeError):
        pass
    with tempfile.TemporaryDirectory(prefix=".stretch-", dir=cache_dir) as tmp:
        tmp = Path(tmp)
        if request[0] == "original":
            y, rate = _load_audio(path)
            y = _resample(y, rate, sample_rate)[:request[1]]
        else:
            y, rate = _stretch_segment(path, request[1], request[2], tmp)
            y = _resample(y, rate, sample_rate)
            # Stretch backends can return slightly longer output (or skip the
            # no-op ratio branch); enforce the requested frame budget here.
            target_frames = max(0, int(round(request[2] * sample_rate)))
            y = y[:target_frames]
        y = np.asarray(y, dtype=np.float32)
        if y.ndim != 1 or not np.isfinite(y).all():
            raise ValueError(f"Invalid aligned samples: {path.name}")
        pending = tmp / "result.wav"
        sf.write(pending, y, sample_rate, subtype="FLOAT")
        _sync(pending)
        record = {"key": key, "frames": len(y), "sha256": _digest(pending)}
        marker = tmp / "result.json"
        marker.write_text(json.dumps(record), encoding="utf-8")
        _sync(marker)
        pending.replace(wav)
        marker.replace(receipt)
        _sync_dir(cache_dir)
    return y, False


def merge_tts_audio(translation_file: Path, tts_dir: Path, session: Path, progress_callback=None) -> tuple[Path, Path]:
    dubbing_file = session / "tmp" / "audio_dubbing.wav"
    timings_file = session / "metadata" / "timings.json"
    cache_dir = session / "segments" / "stretched" / ".alignment-v2"
    dubbing_file.parent.mkdir(parents=True, exist_ok=True)
    timings_file.parent.mkdir(parents=True, exist_ok=True)
    cache_dir.mkdir(parents=True, exist_ok=True)
    data = json.loads(translation_file.read_text(encoding="utf-8"))
    translation = data["translation"]
    if not translation:
        raise ValueError("No translation segments to align")
    tts_files = [tts_dir / f"{i:04d}.wav" for i in range(1, len(translation) + 1)]
    for path in tts_files:
        if not path.is_file():
            raise FileNotFoundError(f"Missing TTS segment: {path}")

    _, sample_rate = _audio_duration(tts_files[0])
    base = _base_speed_factor(translation, tts_files)
    durations = [_audio_duration(p)[0] for p in tts_files]
    signature = ["alignment-v3-gap-budget", _version("audiostretchy"), _version("librosa"), _version("soundfile")]
    workers = _alignment_workers()
    # Use RF64 for potentially large files, retaining WAV for normal clips.
    estimated = max(float(s["end_time"]) for s in translation)/1000 + sum(durations)*1.32
    fmt = "RF64" if estimated*sample_rate*2 >= 3_800_000_000 else "WAV"
    pending_audio = dubbing_file.with_name(".audio_dubbing.pending.wav")
    pending_timings = timings_file.with_name(".timings.pending.json")
    pending_audio.unlink(missing_ok=True)
    pending_timings.unlink(missing_ok=True)
    count = len(translation)
    cursor = hits = predictions = misses = 0
    max_start_drift_ms = window_extension_ms = 0.0
    drifted_segments = 0
    silence = np.zeros(65536, dtype=np.float32)
    def notify(done):
        if progress_callback:
            progress_callback(min(99, int(done/count*100)), f"Aligning audio {done}/{count} clips (cache hits {hits}, workers {workers})")
    try:
        with ThreadPoolExecutor(max_workers=workers, thread_name_prefix="align") as pool, sf.SoundFile(
            pending_audio, "w", samplerate=sample_rate, channels=1, subtype="PCM_16", format=fmt
        ) as writer:
            # Bound resident samples and queued native stretch calls. The
            # timeline remains strictly sequential; only likely independent
            # transforms are speculated in parallel.
            width = max(1, workers*2)
            for start in range(0, count, width):
                end = min(count, start+width)
                hashes = list(pool.map(_digest, tts_files[start:end]))
                futures = []
                for j in range(start, end):
                    target_end_ms = _alignment_target_end_ms(
                        translation, j, durations[j], base
                    )
                    request = _request(
                        translation[j], durations[j], base,
                        float(translation[j]["start_time"]), sample_rate,
                        target_end_ms,
                    )
                    future = pool.submit(_cached_segment, tts_files[j], hashes[j-start], request, sample_rate, cache_dir, signature)
                    futures.append((request, future))
                for j, (predicted, future) in enumerate(futures, start):
                    segment = translation[j]
                    scheduled_start_ms = max(0.0, float(segment["start_time"]))
                    scheduled_start_frame = max(
                        0, int(round(scheduled_start_ms * sample_rate / 1000.0))
                    )
                    real_start_frame = max(scheduled_start_frame, cursor)
                    real_start_ms = real_start_frame * 1000.0 / sample_rate
                    drift_ms = max(
                        0.0,
                        (real_start_frame - scheduled_start_frame)
                        * 1000.0 / sample_rate,
                    )
                    max_start_drift_ms = max(max_start_drift_ms, drift_ms)
                    if drift_ms > MIN_INTER_SENTENCE_GAP_MS:
                        drifted_segments += 1

                    gap = max(0, scheduled_start_frame - cursor)
                    while gap > 0:
                        n = min(gap, len(silence))
                        writer.write(silence[:n])
                        cursor += n
                        gap -= n

                    target_end_ms = _alignment_target_end_ms(
                        translation, j, durations[j], base, real_start_ms
                    )
                    window_extension_ms += max(
                        0.0, target_end_ms - float(segment["end_time"])
                    )
                    actual = _request(
                        segment, durations[j], base, real_start_ms,
                        sample_rate, target_end_ms,
                    )
                    if actual == predicted:
                        y, hit = future.result()
                        predictions += 1
                    else:
                        # Finish/cancel the speculative attempt before running a
                        # different ratio; never change the original timing rule.
                        if not future.cancel():
                            try:
                                future.result()
                            except Exception:
                                # The discarded speculative ratio is not part of the output.
                                pass
                        y, hit = _cached_segment(tts_files[j], hashes[j-start], actual, sample_rate, cache_dir, signature)
                        misses += 1
                    hits += int(hit)
                    writer.write(y)
                    cursor += len(y)
                    real_end_ms = real_start_ms + len(y) / sample_rate * 1000.0
                    segment["actual_start_time"] = int(round(real_start_ms))
                    # Report the actual voice interval, not the subtitle window
                    # or trailing silence reserved before the next sentence.
                    segment["actual_end_time"] = int(round(real_end_ms))
                    notify(j+1)
        _sync(pending_audio)
        pending_timings.write_text(json.dumps({"translation":translation}, ensure_ascii=False, indent=2), encoding="utf-8")
        _sync(pending_timings)
        pending_audio.replace(dubbing_file)
        pending_timings.replace(timings_file)
        _sync_dir(dubbing_file.parent)
        _sync_dir(timings_file.parent)
        if progress_callback:
            progress_callback(100, f"Aligned {count}/{count} clips (cache hits {hits})")
        print(
            f"VideoRoll alignment clips={count} frames={cursor} cache_hits={hits} "
            f"parallel_matches={predictions} recomputed={misses} workers={workers} "
            f"window_extension_ms={window_extension_ms:.1f} max_start_drift_ms={max_start_drift_ms:.1f} "
            f"drifted_segments={drifted_segments}",
            flush=True,
        )
        return dubbing_file, timings_file
    finally:
        pending_audio.unlink(missing_ok=True)
        pending_timings.unlink(missing_ok=True)
