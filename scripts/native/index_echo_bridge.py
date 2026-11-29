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


def checked_audio(result):
    """No text-only, failed, silent or malformed WAV can be checkpointed."""
    if not isinstance(result, dict) or result.get("ok") is not True:
        raise ValueError("Index-Echo segment unsuccessful")
    if result.get("hit_eos") is False:
        raise ValueError("Index-Echo speech generation reached token limit")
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
            try:
                result = super().dub(wav_path, lang, endpoint=endpoint)
            except RuntimeError as e:
                raise ValueError("Index-Echo inference failed") from e
            audio = checked_audio(result)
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
    from index_dub import s2st, separate, timeline

    s2st.S2STClient = checkpointed_client(
        s2st.S2STClient, args.checkpoint_dir, args.revision)
    # Separation runs on CPU to reserve CUDA VRAM for the S2ST server.
    original_separate = separate.separate_vocals

    def strict_separate(in_wav, workdir, model="htdemucs", device=None):
        try:
            return original_separate(in_wav, workdir, model=model, device="cpu")
        except RuntimeError as e:
            raise ValueError("Index-Echo vocal separation failed") from e

    separate.separate_vocals = strict_separate
    # Upstream may crop speech to the next timestamp after limited
    # acceleration. Reject audible truncation instead of silently losing words.
    original_build = timeline.build_track
    original_fit = timeline._fit_segment

    def strict_build(spans, dub_wavs, total_dur, workdir, sr=24000, max_stretch=1.5):
        def strict_fit(wav, slot, directory, idx, rate, max_stretch=1.5):
            y = original_fit(wav, slot, directory, idx, rate, max_stretch)
            start = spans[idx][0]
            cap = min(total_dur, spans[idx + 1][0] if idx + 1 < len(spans)
                      else total_dur) - start
            if len(y) > max(0, int(cap * rate)):
                tail = y[max(0, int(cap * rate)):]
                if len(tail) > int(0.05 * rate) and np.max(np.abs(tail)) > 0.003:
                    raise ValueError("Index-Echo segment would lose speech during alignment")
            return y
        timeline._fit_segment = strict_fit
        try:
            return original_build(spans, dub_wavs, total_dur, workdir, sr, max_stretch)
        finally:
            timeline._fit_segment = original_fit

    timeline.build_track = strict_build
    sys.argv = [str(upstream / "dub_video.py"), *remaining]
    dub_video.main()


if __name__ == "__main__":
    main()
