from __future__ import annotations

import hashlib
import json
import os
import shutil
import tempfile
import re
import subprocess
import uuid
from pathlib import Path

from ..audio_mode import target_text
from ..config import ffmpeg_binary, ffprobe_binary

SUBTITLE_PUNCTUATION = {"，", ",", "；", ";", "：", ":", "。", "?", "？", "!", "！", "、"}
SUBTITLE_PROTECTED_PAIRS = {"《": "》", "（": "）", "【": "】", "「": "」", "『": "』"}
SUBTITLE_CLOSING_QUOTES = {'"', "'", "」", "』", "》", "）", "】", "\u201d", "\u2019", "]"}
SUBTITLE_MIN_FRAGMENT_LEN = 5
SUBTITLE_MIN_DURATION_MS = 200
SUBTITLE_TAIL_BUFFER_MS = 100
SUBTITLE_DURATION_FLOOR_MS = 600


SUBTITLE_FONTS = {
    "zh": "Noto Sans CJK SC",
    "en": "Arial",
}

SUBTITLE_FONT_SIZES = {
    "zh": {"portrait": 12, "landscape": 24},
    "en": {"portrait": 9, "landscape": 18},
}


def _subtitle_style(font: str, size: int, margin_v: int) -> str:
    return (
        f"FontName={font},"
        f"FontSize={size},"
        "PrimaryColour=&H00FFFFFF,"
        "OutlineColour=&H00000000,"
        "BorderStyle=1,"
        "Outline=2,"
        "Alignment=2,"
        f"MarginV={margin_v}"
    )


def _srt_time(ms: int) -> str:
    hours = ms // 3_600_000
    ms -= hours * 3_600_000
    minutes = ms // 60_000
    ms -= minutes * 60_000
    seconds = ms // 1000
    millis = ms - seconds * 1000
    return f"{hours:02d}:{minutes:02d}:{seconds:02d},{millis:03d}"


def _split_protected(text: str) -> list[str]:
    segments: list[str] = []
    buf: list[str] = []
    inside = None
    for ch in text:
        if inside is None and ch in SUBTITLE_PROTECTED_PAIRS:
            inside = SUBTITLE_PROTECTED_PAIRS[ch]
            buf.append(ch)
            continue
        if inside is not None and ch == inside:
            inside = None
            buf.append(ch)
            continue
        if inside is None and ch in SUBTITLE_PUNCTUATION:
            chunk = "".join(buf).strip()
            if chunk:
                segments.append(chunk)
            buf.clear()
            continue
        buf.append(ch)
    tail = "".join(buf).strip()
    if tail:
        segments.append(tail)
    return segments


def _attach_closing_quotes(segments: list[str]) -> list[str]:
    fixed: list[str] = []
    for seg in segments:
        if seg and seg[0] in SUBTITLE_CLOSING_QUOTES and fixed:
            fixed[-1] = f"{fixed[-1]}{seg}".strip()
            continue
        fixed.append(seg.strip())
    return fixed


def _merge_short_fragments(segments: list[str]) -> list[str]:
    merged: list[str] = []
    i = 0
    while i < len(segments):
        cur = segments[i]
        if len(cur.strip()) < SUBTITLE_MIN_FRAGMENT_LEN and i + 1 < len(segments):
            segments[i + 1] = f"{cur}{segments[i + 1]}".strip()
            i += 1
            continue
        merged.append(cur)
        i += 1
    return merged


def _strip_trailing_punct(segments: list[str]) -> list[str]:
    cleaned: list[str] = []
    for item in segments:
        text = item.strip()
        if not text:
            continue
        if text.endswith(("，", ",", "。")):
            text = text[:-1]
        cleaned.append(re.sub(r"\s+", " ", text).strip())
    return cleaned


def split_subtitle_text(text: str) -> list[str]:
    original = (text or "").strip()
    if not original:
        return []
    segments = _split_protected(original)
    if not segments:
        return [original]
    segments = _attach_closing_quotes(segments)
    segments = _merge_short_fragments(segments)
    cleaned = _strip_trailing_punct(segments)
    return cleaned or [original]


def _allocate_durations(fragments: list[str], total_duration: int) -> list[int]:
    if len(fragments) == 1:
        return [total_duration]
    weights = [max(1, len(f.replace(" ", ""))) for f in fragments]
    total_weight = sum(weights)
    durations: list[int] = []
    allocated = 0
    for i, weight in enumerate(weights[:-1]):
        share = round(total_duration * weight / total_weight)
        if total_duration >= SUBTITLE_DURATION_FLOOR_MS:
            ceiling = total_duration - allocated - SUBTITLE_TAIL_BUFFER_MS
            share = max(SUBTITLE_MIN_DURATION_MS, min(share, ceiling))
        else:
            share = max(int(SUBTITLE_MIN_DURATION_MS / 2), share)
        durations.append(share)
        allocated += share
    durations.append(max(SUBTITLE_TAIL_BUFFER_MS, total_duration - allocated))
    return durations


def _segment_times(item: dict) -> tuple[int, int]:
    start = int(item.get("actual_start_time", item["start_time"]))
    end = int(item.get("actual_end_time", item["end_time"]))
    return start, end


def _dst_lang(translation: list[dict]) -> str:
    for item in translation:
        lang = item.get("dst_lang")
        if lang:
            return lang
    return "zh"


def write_srt(translation_file: Path, session: Path) -> Path:
    data = json.loads(translation_file.read_text(encoding="utf-8"))
    translation = data["translation"]
    dst_lang = _dst_lang(translation)
    output_file = session / "metadata" / f"subtitles.{dst_lang}.srt"
    lines: list[str] = []
    idx = 1
    for item in translation:
        start, end = _segment_times(item)
        if end <= start:
            continue
        text = target_text(item)
        fragments = split_subtitle_text(text if isinstance(text, str) else "")
        if not fragments:
            continue
        cursor = start
        for fragment, duration in zip(fragments, _allocate_durations(fragments, end - start)):
            lines.extend([str(idx), f"{_srt_time(cursor)} --> {_srt_time(cursor + duration)}", fragment, ""])
            cursor += duration
            idx += 1
    output_file.write_text("\n".join(lines), encoding="utf-8")
    return output_file


def probe_video_size(video_file: Path) -> tuple[int, int] | None:
    result = subprocess.run(
        [
            ffprobe_binary(),
            "-v",
            "error",
            "-select_streams",
            "v:0",
            "-show_entries",
            "stream=width,height",
            "-of",
            "csv=p=0",
            str(video_file),
        ],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        return None

    lines = result.stdout.strip().splitlines()
    if not lines:
        return None
    parts = lines[0].split(",", maxsplit=1)
    if len(parts) != 2:
        return None
    try:
        return int(parts[0]), int(parts[1])
    except ValueError:
        return None


def get_video_orientation(video_file: Path) -> str:
    size = probe_video_size(video_file)
    if size is None:
        return "landscape"
    width, height = size
    return "portrait" if height > width else "landscape"


def subtitle_style_for_orientation(orientation: str, font: str, lang: str = "zh") -> str:
    sizes = SUBTITLE_FONT_SIZES.get(lang, SUBTITLE_FONT_SIZES["zh"])
    margin_v = 70 if orientation == "portrait" else 5
    return _subtitle_style(font, size=sizes[orientation], margin_v=margin_v)


def _subtitle_filter_path(subtitle_file: Path, session: Path) -> str:
    try:
        return subtitle_file.resolve().relative_to(session.resolve()).as_posix()
    except ValueError as exc:
        raise ValueError("Subtitle file must be inside the session directory.") from exc


def subtitle_filter(video_file: Path, subtitle_file: Path, session: Path) -> str:
    lang = subtitle_file.stem.rsplit(".", 1)[-1]
    font = SUBTITLE_FONTS.get(lang, "Arial")
    style = subtitle_style_for_orientation(get_video_orientation(video_file), font, lang)
    sub_path = _subtitle_filter_path(subtitle_file, session)
    return f"subtitles=filename='{sub_path}':force_style='{style}'"


def _mix_digest(path: Path) -> str:
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def _mix_sync(path: Path) -> None:
    with path.open("rb") as handle:
        os.fsync(handle.fileno())


def mix_dubbing_audio(dubbing_file: Path, bgm_file: Path, session: Path, progress_callback=None) -> Path:
    """Bounded-memory FFmpeg mix, with a content-verified durable receipt."""
    import soundfile as sf

    tmp_dir = session / "tmp"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    output = (tmp_dir / "audio_mixed.m4a").resolve()
    pending = (tmp_dir / "audio_mixed.pending.m4a").resolve()
    receipt = output.with_suffix(".mix.json")
    marker = receipt.with_suffix(".pending.json")
    executable = Path(shutil.which(ffmpeg_binary()) or ffmpeg_binary()).resolve()
    st = executable.stat()
    identity = {"revision": 1, "voice": _mix_digest(dubbing_file),
                "bgm": _mix_digest(bgm_file), "ffmpeg": str(executable),
                "ffmpeg_size": st.st_size, "ffmpeg_mtime_ns": st.st_mtime_ns}
    duration = max(sf.info(dubbing_file).duration, sf.info(bgm_file).duration)
    def notify(percent, message):
        if progress_callback:
            progress_callback(percent, message)
    try:
        saved = json.loads(receipt.read_text(encoding="utf-8"))
        if saved["identity"] == identity and saved["size"] == output.stat().st_size and saved["sha256"] == _mix_digest(output):
            notify(100, "Verified mixed audio cache")
            return output
    except (OSError, ValueError, KeyError, TypeError):
        pass
    receipt.unlink(missing_ok=True)
    pending.unlink(missing_ok=True)
    marker.unlink(missing_ok=True)
    args = [
        str(executable), "-nostdin", "-y", "-nostats", "-loglevel", "error",
        "-progress", "pipe:1", "-stats_period", "2",
        "-i", str(dubbing_file.resolve()), "-i", str(bgm_file.resolve()),
        "-filter_complex",
        "[0:a]aresample=48000,aformat=channel_layouts=stereo,volume=1.0[a0];"
        "[1:a]aresample=48000,aformat=channel_layouts=stereo,volume=0.30[a1];"
        "[a0][a1]amix=inputs=2:duration=longest:normalize=0,alimiter=limit=0.95:level=false:latency=true[aout]",
        "-map", "[aout]", "-c:a", "aac", "-ar", "48000", "-ac", "2", "-b:a", "192k", str(pending),
    ]
    try:
        with tempfile.TemporaryFile() as errors, subprocess.Popen(
            args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=errors,
            text=True, encoding="utf-8", errors="replace"
        ) as child:
            try:
                seconds = 0.0
                speed = ""
                assert child.stdout is not None
                for line in child.stdout:
                    key, _, value = line.strip().partition("=")
                    if key == "out_time_us":
                        try: seconds = max(0.0, int(value)/1_000_000)
                        except ValueError: pass
                    elif key == "speed":
                        speed = value
                    elif key == "progress":
                        percent = min(99, int(100*seconds/duration)) if duration > 0 else 0
                        notify(percent, f"Mixing AAC {seconds:.0f}/{duration:.0f}s · {speed}")
                if child.wait() != 0:
                    errors.seek(max(0, errors.seek(0, os.SEEK_END)-4096))
                    raise RuntimeError("FFmpeg mix failed: "+errors.read().decode(errors="replace"))
            except BaseException:
                if child.poll() is None:
                    child.kill()
                    child.wait()
                raise
        if pending.stat().st_size <= 0:
            raise RuntimeError("Empty mixed audio output")
        _mix_sync(pending)
        record = {"identity":identity,"size":pending.stat().st_size,"sha256":_mix_digest(pending)}
        marker.write_text(json.dumps(record),encoding="utf-8")
        _mix_sync(marker)
        pending.replace(output)
        marker.replace(receipt)
        fd = os.open(tmp_dir, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
        try: os.fsync(fd)
        finally: os.close(fd)
        notify(100, "Mixed audio ready")
        return output
    finally:
        pending.unlink(missing_ok=True)
        marker.unlink(missing_ok=True)


def merge_video(
    video_file: Path,
    dubbing_file: Path | None,
    bgm_file: Path | None,
    timings_file: Path,
    session: Path,
    *,
    output_mode: str = "both",
) -> Path:
    if output_mode not in {"subtitles", "dubbing", "both"}:
        raise ValueError("output_mode must be one of: subtitles, dubbing, both")

    include_dubbing = output_mode in {"dubbing", "both"}
    include_subtitles = output_mode in {"subtitles", "both"}
    if include_dubbing and (dubbing_file is None or bgm_file is None):
        raise ValueError("Dubbing and background audio are required for this output mode.")

    tmp_dir = session / "tmp"
    media_dir = session / "media"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    media_dir.mkdir(parents=True, exist_ok=True)
    final_video = media_dir / "video_final.mp4"

    session_dir = session.resolve()
    video_input = video_file.resolve()

    mixed_audio_output: Path | None = None
    if include_dubbing:
        assert dubbing_file is not None
        assert bgm_file is not None
        mixed_audio_output = mix_dubbing_audio(dubbing_file, bgm_file, session)

    temporary_video = media_dir / f".video_final.{uuid.uuid4().hex}.mp4"
    try:
        command = [ffmpeg_binary(), "-y", "-i", str(video_input)]
        if mixed_audio_output is not None:
            command.extend(["-i", str(mixed_audio_output)])
        if include_subtitles:
            subtitles = write_srt(timings_file, session)
            command.extend(["-vf", subtitle_filter(video_input, subtitles, session_dir)])
        command.extend(["-map", "0:v:0"])
        if mixed_audio_output is not None:
            command.extend(["-map", "1:a:0"])
        else:
            command.extend(["-map", "0:a?"])
        command.extend(["-c:v", "libx264", "-preset", "fast", "-crf", "23"])
        command.extend(["-c:a", "aac"])
        command.extend(["-movflags", "+faststart"])
        if mixed_audio_output is not None:
            command.append("-shortest")
        command.append(str(temporary_video.resolve()))
        subprocess.run(command, check=True, cwd=session_dir)
        temporary_video.replace(final_video)
        return final_video
    except Exception:
        temporary_video.unlink(missing_ok=True)
        raise
