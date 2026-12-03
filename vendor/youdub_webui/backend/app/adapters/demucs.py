from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any, Callable

import numpy as np
import soundfile as sf

from ..config import REPO_ROOT, ffmpeg_binary, ffprobe_binary
from ..devices import resolve_device


SHIFTS = 3
DEFAULT_CHUNK_SECONDS = 180
OVERLAP_SECONDS = 10
FINALIZE_BLOCK_FRAMES = 1 << 20
LARGE_WAVE_FORMAT = "RF64"


def _device() -> str:
    return resolve_device("demucs").selected


def _chunk_seconds() -> int:
    raw = os.getenv("DEMUCS_CHUNK_SECONDS", "").strip()
    if not raw:
        return DEFAULT_CHUNK_SECONDS
    try:
        value = int(raw)
    except ValueError as exc:
        raise RuntimeError("DEMUCS_CHUNK_SECONDS must be a positive integer.") from exc
    if value <= 0:
        raise RuntimeError("DEMUCS_CHUNK_SECONDS must be a positive integer.")
    return value


def _shifts() -> int:
    raw = os.getenv("DEMUCS_SHIFTS", str(SHIFTS)).strip()
    try:
        value = int(raw)
    except ValueError as exc:
        raise RuntimeError("DEMUCS_SHIFTS must be an integer between 1 and 3.") from exc
    if value not in (1, 2, 3):
        raise RuntimeError("DEMUCS_SHIFTS must be an integer between 1 and 3.")
    return value


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        while block := f.read(4 * 1024 * 1024):
            digest.update(block)
    return digest.hexdigest()


def _pcm_sha256(path: Path) -> str:
    """Fingerprint decoded samples, not volatile WAV container metadata."""
    digest = hashlib.sha256()
    with sf.SoundFile(path) as reader:
        digest.update(f"{reader.samplerate}:{reader.channels}:{len(reader)}:f32le".encode())
        while True:
            block = reader.read(FINALIZE_BLOCK_FRAMES, dtype="float32", always_2d=True)
            if not len(block):
                break
            digest.update(np.asarray(block, dtype="<f4").tobytes())
    return digest.hexdigest()


def _sync_file(path: Path) -> None:
    with path.open("rb") as f:
        os.fsync(f.fileno())


def _sync_dir(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _atomic_json(path: Path, value: dict) -> None:
    pending = path.with_suffix(".pending")
    with pending.open("w", encoding="utf-8") as f:
        json.dump(value, f, sort_keys=True)
        f.flush()
        os.fsync(f.fileno())
    pending.replace(path)
    _sync_dir(path.parent)


def _chunk_paths(root: Path, index: int) -> tuple[Path, Path, Path, Path]:
    prefix = f"{index:06d}"
    return (root / f"{prefix}.vocals.rf64", root / f"{prefix}.bgm.rf64",
            root / f"{prefix}.tails.npz", root / f"{prefix}.json")


def _read_checkpoint(root: Path, index: int, window: tuple[int, int, int],
                     rate: int, channels: int, identity: dict):
    vocals, bgm, tail_file, marker = _chunk_paths(root, index)
    try:
        record = json.loads(marker.read_text(encoding="utf-8"))
        if record["identity"] != identity or record["window"] != list(window):
            return None
        frames = window[1] - window[0]
        for path in (vocals, bgm):
            info = sf.info(path)
            if (info.frames, info.samplerate, info.channels, info.subtype) != (frames, rate, channels, "FLOAT"):
                return None
        if [_sha256(p) for p in (vocals, bgm, tail_file)] != record["sha256"]:
            return None
        with np.load(tail_file, allow_pickle=False) as data:
            tails = {k: data[k].copy() for k in ("vocals", "bgm")}
        if any(t.shape != (window[2]-window[1], channels) or not np.isfinite(t).all() for t in tails.values()):
            return None
        peaks = {k: float(record["peaks"][k]) for k in ("vocals", "bgm")}
        if any(not np.isfinite(p) or p < 0 for p in peaks.values()):
            return None
        return tails, peaks
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, EOFError, zipfile.BadZipFile):
        return None


def _commit_checkpoint(root: Path, index: int, window: tuple[int,int,int],
                       identity: dict, tails: dict, peaks: dict) -> None:
    vocals, bgm, tail_file, marker = _chunk_paths(root, index)
    with tail_file.open("wb") as f:
        np.savez(f, **tails)
        f.flush()
        os.fsync(f.fileno())
    for path in (vocals, bgm):
        _sync_file(path)
    _atomic_json(marker, {"identity": identity, "window": list(window),
        "peaks": peaks, "sha256": [_sha256(p) for p in (vocals, bgm, tail_file)]})


def _demucs_progress(info: dict, shifts: int) -> int:
    models = max(1, int(info.get("models") or 1))
    model_index = max(0, int(info.get("model_idx_in_bag") or 0))
    shift_index = max(0, int(info.get("shift_idx") or 0))
    audio_length = max(0, int(info.get("audio_length") or 0))
    segment_offset = max(0, int(info.get("segment_offset") or 0))
    segment_ratio = min(segment_offset / audio_length, 1) if audio_length else 0
    total_units = max(1, models * shifts)
    completed_units = model_index * shifts + shift_index + segment_ratio
    return max(0, min(99, int(completed_units / total_units * 100)))


def _chunk_plan(
    total_frames: int, chunk_frames: int, overlap_frames: int
) -> list[tuple[int, int, int]]:
    """Return (owned start, owned stop, read stop) windows for the whole track."""
    if total_frames <= 0:
        return []
    if chunk_frames <= 0:
        raise ValueError("chunk_frames must be positive")
    if overlap_frames < 0:
        raise ValueError("overlap_frames must not be negative")

    plan: list[tuple[int, int, int]] = []
    start = 0
    while start < total_frames:
        stop = min(start + chunk_frames, total_frames)
        if total_frames - stop <= overlap_frames:
            stop = total_frames
        plan.append((start, stop, min(stop + overlap_frames, total_frames)))
        start = stop
    return plan


def _crossfade(tail: np.ndarray, head: np.ndarray) -> np.ndarray:
    """Linearly blend the previous window's context into the next window."""
    length = min(len(tail), len(head))
    if length <= 0:
        return head
    ramp = np.linspace(0.0, 1.0, length, endpoint=False, dtype=np.float32)
    ramp = ramp.reshape(-1, *([1] * (head.ndim - 1)))
    blended = head.copy()
    blended[:length] = tail[:length] * (1.0 - ramp) + head[:length] * ramp
    return blended


def _probe_audio_channels(video_file: Path) -> int:
    result = subprocess.run(
        [
            ffprobe_binary(),
            "-v",
            "error",
            "-select_streams",
            "a:0",
            "-show_entries",
            "stream=channels",
            "-of",
            "default=noprint_wrappers=1:nokey=1",
            str(video_file),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    raw = result.stdout.strip()
    try:
        channels = int(raw)
    except ValueError as exc:
        raise RuntimeError(
            f"FFprobe returned an invalid channel count for the first audio stream: {raw!r}"
        ) from exc
    if channels <= 0:
        raise RuntimeError(
            f"FFprobe returned an invalid channel count for the first audio stream: {raw!r}"
        )
    return channels


def _extract_audio(
    video_file: Path,
    destination: Path,
    sample_rate: int,
    channels: int,
) -> Path:
    """Decode the first stream with Demucs AudioFile's legacy channel semantics."""
    if channels != 2:
        raise RuntimeError(f"Demucs separation expects 2 audio channels, got {channels}.")
    source_channels = _probe_audio_channels(video_file)
    pan = "pan=stereo|c0=c0|c1=c0" if source_channels == 1 else "pan=stereo|c0=c0|c1=c1"
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.unlink(missing_ok=True)
    subprocess.run(
        [
            ffmpeg_binary(),
            "-y",
            "-loglevel",
            "error",
            "-i",
            str(video_file),
            "-vn",
            "-map",
            "0:a:0",
            "-af",
            pan,
            "-ar",
            str(sample_rate),
            "-c:a",
            "pcm_f32le",
            "-rf64",
            "auto",
            str(destination),
        ],
        check=True,
    )
    if not destination.exists() or destination.stat().st_size == 0:
        raise RuntimeError(f"FFmpeg produced no audio for separation: {video_file}")
    return destination


def _finalize(
    source: Path | list[Path],
    destination: Path,
    peak: float,
    sample_rate: int,
    channels: int,
) -> None:
    """Apply Demucs-compatible global peak rescaling in a streaming second pass."""
    scale = 1.0 / max(1.01 * peak, 1.0)
    destination.parent.mkdir(parents=True, exist_ok=True)
    sources = [source] if isinstance(source, Path) else source
    with sf.SoundFile(
        destination, "w", samplerate=sample_rate, channels=channels,
        subtype="PCM_16", format=LARGE_WAVE_FORMAT,
    ) as writer:
        for part in sources:
            with sf.SoundFile(part) as reader:
                while True:
                    block = reader.read(FINALIZE_BLOCK_FRAMES, dtype="float32", always_2d=True)
                    if len(block) == 0:
                        break
                    writer.write(block * scale)


def _prefetch_window(path: Path, start: int, stop: int) -> np.ndarray:
    # Separate file handle: never race the main reader's seek position.
    with sf.SoundFile(path) as reader:
        reader.seek(start)
        samples = reader.read(stop-start, dtype="float32", always_2d=True)
    if len(samples) != stop-start:
        raise RuntimeError("Demucs prefetch returned incomplete audio")
    return samples


def _separate_window(
    *,
    reader: sf.SoundFile,
    separator: Any,
    torch_module: Any,
    sample_rate: int,
    own_start: int,
    own_stop: int,
    window_stop: int,
    writers: dict[str, sf.SoundFile],
    tails: dict[str, np.ndarray | None],
    peaks: dict[str, float],
    compute_gate=None,
    ensemble_workers=1,
    prefetched=None,
) -> None:
    """Infer and write one window while retaining only overlap tails on return."""
    window = None
    window_channels_first = None
    mix = None
    origin = None
    stems = None
    vocals = None
    bgm = None
    name = None
    stem = None
    samples = None
    core = None
    previous = None
    completed = False
    try:
        if prefetched is None:
            reader.seek(own_start)
            window = reader.read(window_stop - own_start, dtype="float32", always_2d=True)
        else:
            window = prefetched
            if len(window) != window_stop-own_start:
                raise RuntimeError("Demucs prefetched window length mismatch")
        window_channels_first = np.ascontiguousarray(window.T)
        mix = torch_module.from_numpy(window_channels_first)
        if compute_gate is None:
            origin, stems = separator.separate_tensor(mix, sample_rate)
        else:
            kwargs={"compute_gate":compute_gate}
            if ensemble_workers==2:kwargs["ensemble_workers"]=2
            origin, stems = separator.separate_tensor(mix, sample_rate, **kwargs)

        vocals = stems.get("vocals")
        if vocals is None:
            raise RuntimeError("Demucs returned no vocals stem.")
        for name, stem in stems.items():
            if name == "vocals":
                continue
            bgm = stem if bgm is None else bgm + stem
        if bgm is None:
            raise RuntimeError("Demucs returned no accompaniment stems.")

        own_frames = own_stop - own_start
        for name, stem in (("vocals", vocals), ("bgm", bgm)):
            samples = stem.detach().cpu().numpy().T
            core = samples[:own_frames]
            previous = tails[name]
            if previous is not None:
                core = _crossfade(previous, core)
            peaks[name] = max(
                peaks[name],
                float(np.abs(core).max(initial=0.0)),
            )
            writers[name].write(core)
            tails[name] = samples[own_frames:].copy()
        completed = True
    finally:
        if not completed:
            tails["vocals"] = None
            tails["bgm"] = None
        window = None
        window_channels_first = None
        mix = None
        origin = None
        stems = None
        vocals = None
        bgm = None
        name = None
        stem = None
        samples = None
        core = None
        previous = None
        separator = None
        torch_module = None


def separate_audio(
    video_file: Path,
    session: Path,
    progress_callback: Callable[[int, str], None] | None = None,
) -> tuple[Path, Path]:
    chunk_seconds = _chunk_seconds()
    shifts = _shifts()
    media_dir = session / "media"
    vocals_file = media_dir / "audio_vocals.wav"
    bgm_file = media_dir / "audio_bgm.wav"
    vocals_pending = media_dir / ".audio_vocals.pending.wav"
    bgm_pending = media_dir / ".audio_bgm.pending.wav"
    output_files = (vocals_file, bgm_file, vocals_pending, bgm_pending)
    for path in output_files:
        path.unlink(missing_ok=True)

    demucs_path = _demucs_source_path()
    sys.path.insert(0, str(demucs_path))

    import torch
    from demucs.api import Separator

    progress_state = {"index": 0, "total": 1, "last": -1}

    def emit_progress(progress: int) -> None:
        if progress_callback is None:
            return
        progress = max(progress_state["last"], min(99, progress))
        progress_state["last"] = progress
        progress_callback(
            progress,
            f"Separating audio {progress}% "
            f"(part {progress_state['index'] + 1}/{progress_state['total']})",
        )

    def report_progress(info: dict) -> None:
        within = _demucs_progress(info, shifts) / 100.0
        total = max(1, progress_state["total"])
        emit_progress(int((progress_state["index"] + within) / total * 100))

    tmp_dir = session / "tmp"
    source_wav = tmp_dir / "demucs_input.wav"
    checkpoint = session / ".demucs-resume-v1"
    checkpoint.mkdir(parents=True, exist_ok=True)
    temporary_files = (source_wav, tmp_dir / "demucs_vocals.raw.rf64", tmp_dir / "demucs_bgm.raw.rf64")
    for path in temporary_files:
        path.unlink(missing_ok=True)

    separator = None
    sample_rate = 0
    channels = 0
    peaks = None
    reader = None
    vocals_writer = None
    bgm_writer = None
    plan = None
    writers = None
    tails = None
    try:
        from contextlib import nullcontext
        compute_gate = None
        dubbing_unit = nullcontext
        if os.getenv("VIDEOROLL_V2_CUDA_ASR_ADAPTIVE") == "1" and os.getenv("VIDEOROLL_YOUDUB_RUNTIME"):
            from gpu_cooperative import dubbing_enabled, torch_dubbing_unit
            if dubbing_enabled() and str(_device()).startswith("cuda"):
                dubbing_unit = torch_dubbing_unit
                compute_gate = torch_dubbing_unit
        ensemble_workers=1
        if compute_gate is not None and os.getenv("VIDEOROLL_DEMUCS_ENSEMBLE_WORKERS")=="2":
            from gpu_cooperative import torch_stream_dubbing_unit
            compute_gate=torch_stream_dubbing_unit
            ensemble_workers=2
        with dubbing_unit():
            separator = Separator(
                model="htdemucs_ft",
                device=_device(),
                progress=True,
                shifts=shifts,
                callback=report_progress,
            )
        sample_rate = separator.samplerate
        channels = separator.audio_channels
        _extract_audio(video_file, source_wav, sample_rate, channels)
        peaks = {"vocals": 0.0, "bgm": 0.0}
        identity = {"schema": 2, "audio_sha256": _pcm_sha256(source_wav),
                    "model": "htdemucs_ft", "device": _device(), "rate": sample_rate,
                    "channels": channels, "chunk_seconds": chunk_seconds,
                    "overlap_seconds": OVERLAP_SECONDS, "shifts": shifts}
        vocal_parts, bgm_parts = [], []
        reuse_prefix = True

        with sf.SoundFile(source_wav) as reader, ThreadPoolExecutor(max_workers=1) as prefetcher:
            plan = _chunk_plan(
                len(reader),
                chunk_seconds * sample_rate,
                OVERLAP_SECONDS * sample_rate,
            )
            if not plan:
                raise RuntimeError(f"Extracted audio is empty: {source_wav}")
            progress_state["total"] = len(plan)
            tails: dict[str, np.ndarray | None] = {"vocals": None, "bgm": None}

            pending_read = None
            for index, (own_start, own_stop, window_stop) in enumerate(plan):
                # At most one next-window CPU read overlaps GPU inference.
                current_audio = pending_read.result() if pending_read is not None else None
                pending_read = None
                progress_state["index"] = index
                window = (own_start, own_stop, window_stop)
                vocals_raw, bgm_raw, tail_path, marker = _chunk_paths(checkpoint, index)
                saved = _read_checkpoint(checkpoint, index, window, sample_rate, channels, identity) if reuse_prefix else None
                if saved is not None:
                    tails, peaks = saved
                else:
                    if reuse_prefix:
                        # Later chunks depend on the previous window's tail. Once
                        # the contiguous prefix breaks, invalidate all later receipts
                        # before regenerating anything (including after a crash).
                        for p in checkpoint.glob("*.json"):
                            if p.stem.isdigit() and int(p.stem) >= index:
                                p.unlink()
                        _sync_dir(checkpoint)
                        reuse_prefix = False
                    if index+1 < len(plan):
                        next_start, _, next_stop = plan[index+1]
                        pending_read = prefetcher.submit(_prefetch_window, source_wav, next_start, next_stop)
                    with (
                        sf.SoundFile(vocals_raw, "w", samplerate=sample_rate,
                                     channels=channels, subtype="FLOAT", format=LARGE_WAVE_FORMAT) as vocals_writer,
                        sf.SoundFile(bgm_raw, "w", samplerate=sample_rate,
                                     channels=channels, subtype="FLOAT", format=LARGE_WAVE_FORMAT) as bgm_writer,
                    ):
                        _separate_window(
                            reader=reader, separator=separator, torch_module=torch,
                            sample_rate=sample_rate, own_start=own_start, own_stop=own_stop,
                            window_stop=window_stop, writers={"vocals": vocals_writer, "bgm": bgm_writer},
                            tails=tails, peaks=peaks, compute_gate=compute_gate, ensemble_workers=ensemble_workers,
                            prefetched=current_audio,
                        )
                    _commit_checkpoint(checkpoint, index, window, identity, tails, peaks)
                current_audio = None
                vocal_parts.append(vocals_raw)
                bgm_parts.append(bgm_raw)
                emit_progress(int((index + 1) / len(plan) * 100))

        _finalize(vocal_parts[0] if len(vocal_parts)==1 else vocal_parts, vocals_pending, peaks["vocals"], sample_rate, channels)
        _finalize(bgm_parts[0] if len(bgm_parts)==1 else bgm_parts, bgm_pending, peaks["bgm"], sample_rate, channels)
        _sync_file(vocals_pending)
        _sync_file(bgm_pending)
        vocals_pending.replace(vocals_file)
        bgm_pending.replace(bgm_file)
        _sync_dir(media_dir)
        # A cleanup error is not a failed separation; the next explicit reset
        # or resource cleanup can remove any remaining validated checkpoint.
        shutil.rmtree(checkpoint, ignore_errors=True)
    except BaseException:
        for path in output_files:
            path.unlink(missing_ok=True)
        raise
    finally:
        separator = None
        reader = None
        vocals_writer = None
        bgm_writer = None
        plan = None
        writers = None
        if tails is not None:
            tails["vocals"] = None
            tails["bgm"] = None
        tails = None
        peaks = None
        torch = None
        for path in temporary_files:
            path.unlink(missing_ok=True)
        vocals_pending.unlink(missing_ok=True)
        bgm_pending.unlink(missing_ok=True)

    return vocals_file, bgm_file


def _demucs_source_path() -> Path:
    demucs_path = REPO_ROOT / "submodule" / "demucs"
    api_file = demucs_path / "demucs" / "api.py"
    if api_file.exists():
        return demucs_path
    raise RuntimeError(
        "Demucs source submodule is missing or incomplete. "
        "Clone this repository with git and run: git submodule update --init --recursive. "
        "Do not use GitHub Download ZIP because it does not include submodules."
    )
