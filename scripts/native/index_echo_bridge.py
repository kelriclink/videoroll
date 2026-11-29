#!/usr/bin/env python3
"""VideoRoll's strict wrapper around the official Index-Translate video-dub.
The upstream pipeline owns separation, VAD, S2ST, alignment and muxing.
This adapter only adds durable segment receipts and fails closed on
incomplete speech generation. It never loads model weights itself.
"""
import argparse
import base64
import re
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


def text_units(text):
    return re.findall(r"[A-Za-z0-9]+|[\u3400-\u9fff\u3040-\u30ff]", text.lower())


def quality_check(result, source_duration):
    src = result.get("src_line") or result.get("zh") or ""
    tgt = result.get("text") or ""
    a, b = text_units(src), text_units(tgt)
    if not a or not b:
        raise ValueError("Index-Echo source or target transcript absent")
    # Conservative mechanical checks, not a semantic translation score.
    # English words and CJK characters are intentionally different units.
    if len(a) >= 8 and len(b) < max(3, int(len(a) * 0.45)):
        raise ValueError("Index-Echo suspected omitted translation")
    if len(b) >= 12:
        for n in range(1, min(12, len(b) // 4) + 1):
            if any(b[i:i+n] * 4 == b[i:i+4*n] for i in range(len(b)-4*n+1)):
                raise ValueError("Index-Echo repeated phrase")
    with sf.SoundFile(io.BytesIO(result["_wav_bytes"])) as f:
        seconds = f.frames / f.samplerate
    if seconds < max(0.16, min(1.0, source_duration * 0.13)):
        raise ValueError("Index-Echo anomalously short speech")
    if len(b) >= 8 and seconds < len(b) / 18:
        raise ValueError("Index-Echo implausibly fast or incomplete speech")
    result["zh"] = src
    return {"source_seconds": source_duration, "speech_seconds": seconds}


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


def checkpointed_client(base, root, revision, strict=False, job_attempt=1):
    root.mkdir(parents=True, exist_ok=True)

    class CheckedClient(base):
        def dub(self, wav_path, lang, endpoint="/s2st"):
            if endpoint != "/s2st" or lang != "zh":
                raise ValueError("VideoRoll requires Chinese speech output")
            with open(wav_path, "rb") as f:
                source = hashlib.sha256(f.read()).hexdigest()
            key = hashlib.sha256(
                json.dumps([2 if strict else 1, revision, source, lang, endpoint],
                           separators=(",", ":")).encode()
            ).hexdigest()
            source_duration = sf.info(wav_path).duration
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
                    if strict:
                        quality_check(result, source_duration)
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
                    self.quality_seed = (42 + max(0, job_attempt-1)*1009 + attempt*7919) % 2147483647
                    result = super().dub(wav_path, lang, endpoint=endpoint)
                    audio = checked_audio(result)
                    if strict:
                        quality_check(result, source_duration)
                    break
                except (RuntimeError, ValueError, OSError) as e:
                    if attempt == 2:
                        if isinstance(e, IncompleteSpeech):
                            raise IncompleteSpeech("Index-Echo speech generation reached token limit after 3 segment attempts") from e
                        raise ValueError("Index-Echo segment failed validation or inference after 3 attempts") from e
                    print(f"      VideoRoll: segment retry {attempt + 2}/3 ({type(e).__name__})", flush=True)
            meta = {k: result[k] for k in ("ok", "text", "zh", "src_line", "lang", "gen_s", "hit_eos")
                    if k in result}
            atomic_write(audio_path, audio)
            atomic_write(meta_path, json.dumps(
                {"sha256": hashlib.sha256(audio).hexdigest(), "seed": self.quality_seed, "result": meta},
                ensure_ascii=False).encode())
            return result

    return CheckedClient


def prefer_sentence_boundaries(spans, srt_path, max_dur):
    """Merge adjacent acoustic spans across nonterminal subtitle cues.
    Never fabricate word timestamps, skip a speech span, or exceed the model cap.
    """
    def stamp(raw):
        h, m, s = raw.replace(",", ".").split(":")
        return int(h)*3600 + int(m)*60 + float(s)
    boundaries = []
    for block in re.split(r"\n\s*\n", Path(srt_path).read_text(encoding="utf-8-sig").replace("\r", "")):
        rows = block.splitlines()
        timing = next((i for i, row in enumerate(rows) if "-->" in row), None)
        if timing is None:
            continue
        text = " ".join(rows[timing+1:])
        if re.search(r"[。！？.!?][\s\"'”’）)]*$", text):
            boundaries.append(stamp(rows[timing].split("-->")[1].strip().split()[0]))
    if not boundaries:
        return spans
    merged = []
    for start, end in spans:
        if merged and start - merged[-1][1] <= 0.65 and end - merged[-1][0] <= max_dur and not any(abs(x-merged[-1][1]) <= 0.35 for x in boundaries):
            merged[-1] = (merged[-1][0], end)
        else:
            merged.append((start, end))
    return merged


def install_quality_audio(media, stereo_extract=True):
    # Preserve the original stereo/high-bandwidth input for Demucs. The
    # upstream still resamples ONLY the vocal stem for S2ST.
    def extract(video, out, sr=16000):
        media.run(["ffmpeg", "-y", "-i", video, "-vn", "-ac", "2" if stereo_extract else "1", "-ar", "48000" if stereo_extract else str(sr),
                   "-c:a", "pcm_s16le", out])

    def mix(base, over, out, base_vol=0.9, over_vol=1.0, sr=24000):
        media.run(["ffmpeg", "-y", "-i", base, "-i", over, "-filter_complex",
                   "[0:a]aresample=48000,aformat=channel_layouts=stereo,volume=0.65[bg];"
                   "[1:a]aresample=48000,aformat=channel_layouts=stereo,loudnorm=I=-16:TP=-2:LRA=7,aresample=48000,asplit=2[voice][side];"
                   "[bg][side]sidechaincompress=threshold=0.025:ratio=5:attack=20:release=250[duck];"
                   "[duck][voice]amix=inputs=2:duration=longest:normalize=0,alimiter=limit=0.85:level=false[mix]",
                   "-map", "[mix]", "-ar", "48000", "-ac", "2", "-c:a", "pcm_s16le", out])

    def mux(video, audio, out, audio_codec="aac"):
        media.run(["ffmpeg", "-y", "-i", video, "-i", audio, "-map", "0:v:0", "-map", "1:a:0",
                   "-c:v", "copy", "-c:a", "aac", "-b:a", "192k", "-ar", "48000", "-ac", "2", "-shortest", out])
        return out

    media.extract_audio = extract
    media.mix_audio = mix
    media.mux_video_audio = mux


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--upstream", required=True, type=Path)
    p.add_argument("--checkpoint-dir", required=True, type=Path)
    p.add_argument("--revision", required=True)
    p.add_argument("--quality-v2", action="store_true")
    p.add_argument("--job-attempt", type=int, default=1)
    p.add_argument("--reference-srt", type=Path)
    args, remaining = p.parse_known_args()
    upstream = args.upstream.resolve(strict=True)
    if not (upstream / "dub_video.py").is_file():
        p.error("official video-dub directory missing")
    sys.path.insert(0, str(upstream))
    import dub_video
    from index_dub import s2st, separate, segment, timeline, media

    base_client = s2st.S2STClient
    if args.quality_v2:
        import requests

        class SeededClient(base_client):
            def dub(self, wav_path, lang, endpoint="/s2st"):
                with open(wav_path, "rb") as f:
                    response = requests.post(
                        self.base_url + endpoint,
                        files={"file": ("seg.wav", f, "audio/wav")},
                        data={"lang": lang},
                        headers={"x-videoroll-echo-seed": str(self.quality_seed)},
                        timeout=self.timeout)
                response.raise_for_status()
                data = response.json()
                if not data.get("ok"):
                    raise ValueError("Index-Echo inference rejected segment")
                encoded = data.pop("audio_b64", None)
                if encoded is not None:
                    data["_wav_bytes"] = base64.b64decode(encoded, validate=True)
                return data

        base_client = SeededClient
    s2st.S2STClient = checkpointed_client(
        base_client, args.checkpoint_dir, args.revision,
        strict=args.quality_v2, job_attempt=args.job_attempt)
    # Separation runs on CPU to reserve CUDA VRAM for the S2ST server.
    separate.separate_vocals = cached_separation(separate.separate_vocals, args.checkpoint_dir / "stems")
    segment.segment_audio = cached_segmentation(segment.segment_audio, args.checkpoint_dir / "vad")
    if args.quality_v2:
        install_quality_audio(media, stereo_extract="--no-separate" not in remaining)
        if args.reference_srt:
            original_segment = segment.segment_audio
            def sentence_segment(wav_path, backend="auto", **kw):
                spans = original_segment(wav_path, backend=backend, **kw)
                return prefer_sentence_boundaries(spans, args.reference_srt, kw.get("max_dur", 9.5))
            segment.segment_audio = sentence_segment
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
            # Do not artificially slow short speech to fill silent time.
            if args.quality_v2:
                y, current_rate = sf.read(wav, dtype="float32")
                if y.ndim > 1:
                    y = y.mean(axis=1)
                if current_rate != rate:
                    raise ValueError("Index-Echo alignment unexpected sample rate")
            else:
                y = original_fit(wav, slot, directory, idx, rate, max_stretch)

            def fits(samples):
                # No audible speech may be cropped, including a short tail.
                return len(samples) <= cap_samples or np.max(np.abs(samples[cap_samples:])) <= 0.003

            def edge_fade(samples):
                if not args.quality_v2:
                    return samples
                samples = samples.copy()
                n = min(int(rate * 0.008), len(samples)//2)
                if n:
                    samples[:n] *= np.linspace(0, 1, n)
                    samples[-n:] *= np.linspace(1, 0, n)
                return samples

            if fits(y):
                return edge_fade(y)
            # Use the actual gap until the next start, not merely the VAD
            # slot. Increase acceleration only when the normal fit cannot
            # preserve speech. Never silently truncate or overlap segments.
            info = sf.info(wav)
            ratio = max(1.0, (info.frames / info.samplerate) / cap * 1.03)
            limit = 1.8 if args.quality_v2 else 2.5
            for factor in sorted(set([min(limit, ratio), min(limit, ratio * 1.12), limit])):
                if factor < 1:
                    continue
                path = os.path.join(directory, f"safe_fit_{idx:04d}.wav")
                media.speed_to_duration(wav, path, factor, rate)
                fitted, _ = sf.read(path)
                if fitted.ndim > 1:
                    fitted = fitted.mean(axis=1)
                if fits(fitted):
                    print(f"      VideoRoll: alignment segment {idx + 1} accelerated {factor:.2f}x", flush=True)
                    return edge_fade(fitted)
            raise ValueError(f"Index-Echo alignment overflow segment {idx + 1}: speech={info.frames / info.samplerate:.2f}s available={cap:.2f}s; cannot preserve speech within {limit}x")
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
