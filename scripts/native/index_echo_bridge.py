#!/usr/bin/env python3
"""VideoRoll's strict wrapper around the official Index-Translate video-dub.
The upstream pipeline owns separation, VAD, S2ST, alignment and muxing.
This adapter only adds durable segment receipts and fails closed on
incomplete speech generation. It never loads model weights itself.
"""
import argparse
import hashlib
import io
import json
import os
import math
import shutil
import sys
import tempfile
from pathlib import Path

import numpy as np
import soundfile as sf


def atomic_write(path, data):
    path = Path(path)
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".partial-", delete=False) as f:
        temp = Path(f.name)
        try:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        except BaseException:
            temp.unlink(missing_ok=True)
            raise
    try:
        os.replace(temp, path)
    finally:
        temp.unlink(missing_ok=True)


def file_sha256(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def atomic_copy(source, target):
    target = Path(target)
    with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".partial-", delete=False) as f:
        temp = Path(f.name)
        try:
            with open(source, "rb") as src:
                shutil.copyfileobj(src, f, length=1024 * 1024)
            f.flush()
            os.fsync(f.fileno())
        except BaseException:
            temp.unlink(missing_ok=True)
            raise
    try:
        os.replace(temp, target)
    finally:
        temp.unlink(missing_ok=True)


def cached_separation(separate, root):
    """Commit the exact stems before VAD. Demucs is not deterministic by default."""
    root = Path(root)
    root.mkdir(parents=True, exist_ok=True)

    def run(in_wav, workdir, model="htdemucs", device=None):
        key = hashlib.sha256(json.dumps([1, model, file_sha256(in_wav)], separators=(",", ":")).encode()).hexdigest()
        folder = root / key
        folder.mkdir(exist_ok=True)
        vocals, instr, proof = folder / "vocals.wav", folder / "instrumental.wav", folder / "stems.json"

        def validate():
            info = json.loads(proof.read_text())
            for path, field in [(vocals, "vocals"), (instr, "instrumental")]:
                if info[field] != file_sha256(path):
                    raise ValueError("stem checksum mismatch")
                audio = sf.info(path)
                if audio.frames <= 0 or audio.samplerate <= 0:
                    raise ValueError("empty stem")
            return str(vocals), str(instr)

        try:
            result = validate()
            print("      VideoRoll: reused verified Demucs stems", flush=True)
            return result
        except (OSError, ValueError, KeyError, TypeError, RuntimeError):
            pass
        try:
            v, i = separate(in_wav, workdir, model=model, device="cpu")
        except RuntimeError as e:
            raise ValueError("Index-Echo vocal separation failed") from e
        atomic_copy(v, vocals)
        atomic_copy(i, instr)
        atomic_write(proof, json.dumps({"vocals": file_sha256(vocals), "instrumental": file_sha256(instr)}).encode())
        return validate()
    return run


def cached_segmentation(segment, root):
    """Pin the VAD spans to the exact speech waveform and settings."""
    root = Path(root)
    root.mkdir(parents=True, exist_ok=True)

    def run(wav_path, backend="auto", **kw):
        key = hashlib.sha256(json.dumps([1, file_sha256(wav_path), backend, kw], sort_keys=True, separators=(",", ":")).encode()).hexdigest()
        path = root / (key + ".json")
        info = sf.info(wav_path)
        duration = info.frames / info.samplerate

        def validate(rows):
            previous = 0.0
            if not isinstance(rows, list) or not rows:
                raise ValueError("Index-Echo no speech detected")
            for row in rows:
                if not isinstance(row, (list, tuple)) or len(row) != 2:
                    raise ValueError("invalid VAD span")
                s, e = row
                if not all(isinstance(x, (int, float)) and math.isfinite(x) for x in (s, e)) or s < previous - 0.000001 or e <= s or e > duration + 0.05:
                    raise ValueError("invalid VAD span timing")
                previous = e
            return [tuple(row) for row in rows]

        try:
            spans = validate(json.loads(path.read_text()))
            print("      VideoRoll: reused verified VAD spans", flush=True)
            return spans
        except (OSError, ValueError, TypeError):
            pass
        spans = validate(list(segment(wav_path, backend=backend, **kw)))
        atomic_write(path, json.dumps(spans).encode())
        return spans
    return run


class IncompleteSpeech(ValueError):
    pass


def checked_audio(result):
    """No text-only, failed, silent or malformed WAV can be checkpointed."""
    if not isinstance(result, dict) or result.get("ok") is not True:
        raise ValueError("Index-Echo segment unsuccessful")
    if result.get("hit_eos") is False:
        raise IncompleteSpeech("Index-Echo speech generation reached token limit")
    text = result.get("text")
    if not isinstance(text, str) or not text.strip():
        raise ValueError("Index-Echo translation absent")
    wav = result.get("_wav_bytes")
    if not isinstance(wav, bytes) or not wav or len(wav) > 32 * 1024 * 1024:
        raise ValueError("Index-Echo waveform missing or oversized")
    with sf.SoundFile(io.BytesIO(wav)) as f:
        if f.samplerate != 24000 or f.frames <= 0 or f.channels != 1:
            raise ValueError("Index-Echo waveform format invalid")
        if f.frames / f.samplerate > 120:
            raise ValueError("Index-Echo waveform duration exceeds bound")
        y = f.read(dtype="float32")
    if not np.isfinite(y).all() or np.max(np.abs(y)) < 1e-4:
        raise ValueError("Index-Echo waveform is silent or non-finite")
    return wav


def checkpointed_client(base, root, revision):
    root.mkdir(parents=True, exist_ok=True)

    class CheckedClient(base):
        def dub(self, wav_path, lang, endpoint="/s2st"):
            if endpoint != "/s2st" or lang != "zh":
                raise ValueError("VideoRoll requires Chinese speech output")
            with open(wav_path, "rb") as f:
                source = hashlib.sha256(f.read()).hexdigest()
            key = hashlib.sha256(
                json.dumps([1, revision, source, lang, endpoint],
                           separators=(",", ":")).encode()
            ).hexdigest()
            audio_path = root / (key + ".wav")
            meta_path = root / (key + ".json")
            if meta_path.exists():
                try:
                    meta = json.loads(meta_path.read_text())
                    audio = audio_path.read_bytes()
                    if meta.get("sha256") != hashlib.sha256(audio).hexdigest():
                        raise ValueError("segment checksum mismatch")
                    result = dict(meta["result"], _wav_bytes=audio)
                    checked_audio(result)
                    return result
                except (OSError, ValueError, KeyError, TypeError):
                    # A damaged local checkpoint is safe to regenerate.
                    pass
            # A ValueError rather than RuntimeError escapes upstream's
            # intentional original-audio fallback.
            # Retry only this segment, not the entire video. A token-limited
            # response is never committed, even when HTTP status is 200.
            for attempt in range(3):
                try:
                    result = super().dub(wav_path, lang, endpoint=endpoint)
                    audio = checked_audio(result)
                    break
                except (RuntimeError, ValueError) as e:
                    if attempt == 2:
                        if isinstance(e, IncompleteSpeech):
                            raise IncompleteSpeech("Index-Echo speech generation reached token limit after 3 segment attempts") from e
                        raise ValueError("Index-Echo segment failed validation or inference after 3 attempts") from e
                    print(f"      VideoRoll: segment retry {attempt + 2}/3 ({type(e).__name__})", flush=True)
            meta = {k: result[k] for k in ("ok", "text", "zh", "lang", "gen_s", "hit_eos")
                    if k in result}
            atomic_write(audio_path, audio)
            atomic_write(meta_path, json.dumps(
                {"sha256": hashlib.sha256(audio).hexdigest(), "result": meta},
                ensure_ascii=False).encode())
            return result

    return CheckedClient


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--upstream", required=True, type=Path)
    p.add_argument("--checkpoint-dir", required=True, type=Path)
    p.add_argument("--revision", required=True)
    args, remaining = p.parse_known_args()
    upstream = args.upstream.resolve(strict=True)
    if not (upstream / "dub_video.py").is_file():
        p.error("official video-dub directory missing")
    sys.path.insert(0, str(upstream))
    import dub_video
    from index_dub import s2st, separate, segment, timeline, media

    s2st.S2STClient = checkpointed_client(
        s2st.S2STClient, args.checkpoint_dir, args.revision)
    # Separation runs on CPU to reserve CUDA VRAM for the S2ST server.
    separate.separate_vocals = cached_separation(separate.separate_vocals, args.checkpoint_dir / "stems")
    segment.segment_audio = cached_segmentation(segment.segment_audio, args.checkpoint_dir / "vad")
    # Upstream may crop speech to the next timestamp after limited
    # acceleration. Reject audible truncation instead of silently losing words.
    original_build = timeline.build_track
    original_fit = timeline._fit_segment

    def strict_build(spans, dub_wavs, total_dur, workdir, sr=24000, max_stretch=1.5):
        def strict_fit(wav, slot, directory, idx, rate, max_stretch=1.5):
            start = spans[idx][0]
            end = min(total_dur, spans[idx + 1][0] if idx + 1 < len(spans) else total_dur)
            cap_samples = max(0, int(end * rate) - int(start * rate))
            cap = cap_samples / rate
            if cap <= 0:
                raise ValueError(f"Index-Echo alignment invalid slot {idx + 1}")
            y = original_fit(wav, slot, directory, idx, rate, max_stretch)

            def fits(samples):
                # No audible speech may be cropped, including a short tail.
                return len(samples) <= cap_samples or np.max(np.abs(samples[cap_samples:])) <= 0.003

            if fits(y):
                return y
            # Use the actual gap until the next start, not merely the VAD
            # slot. Increase acceleration only when the normal fit cannot
            # preserve speech. Never silently truncate or overlap segments.
            info = sf.info(wav)
            ratio = max(1.0, (info.frames / info.samplerate) / cap * 1.03)
            for factor in sorted(set([min(2.5, ratio), min(2.5, ratio * 1.12), 2.5])):
                if factor < 1:
                    continue
                path = os.path.join(directory, f"safe_fit_{idx:04d}.wav")
                media.speed_to_duration(wav, path, factor, rate)
                fitted, _ = sf.read(path)
                if fitted.ndim > 1:
                    fitted = fitted.mean(axis=1)
                if fits(fitted):
                    print(f"      VideoRoll: alignment segment {idx + 1} accelerated {factor:.2f}x", flush=True)
                    return fitted
            raise ValueError(f"Index-Echo alignment overflow segment {idx + 1}: speech={info.frames / info.samplerate:.2f}s available={cap:.2f}s; cannot preserve speech within 2.5x")
        timeline._fit_segment = strict_fit
        try:
            return original_build(spans, dub_wavs, total_dur, workdir, sr, max_stretch)
        finally:
            timeline._fit_segment = original_fit

    timeline.build_track = strict_build
    sys.argv = [str(upstream / "dub_video.py"), *remaining]
    dub_video.main()


if __name__ == "__main__":
    try:
        main()
    except IncompleteSpeech:
        print("VIDEOROLL_ECHO_ERROR token_limit", file=sys.stderr, flush=True)
        raise
    except Exception as error:
        message = str(error)
        category = ("alignment_overflow" if "alignment" in message else
                    "separation_failed" if "separation" in message else
                    "segment_validation" if "segment" in message or "waveform" in message else
                    "pipeline_failed")
        print(f"VIDEOROLL_ECHO_ERROR {category}", file=sys.stderr, flush=True)
        raise
