from __future__ import annotations

import json
from pathlib import Path


def _start_pad(idx: int, utts: list, start_pad: int, end_pad: int, min_gap: int) -> int:
    orig_start = utts[idx]["start_time"]
    if idx == 0:
        return max(0, orig_start - start_pad)

    prev_end = utts[idx - 1]["end_time"]
    gap = orig_start - prev_end
    total = start_pad + end_pad

    if gap >= total + min_gap:
        return orig_start - start_pad
    if gap > min_gap:
        share = int((gap - min_gap) * start_pad / total)
        return orig_start - share
    return prev_end + gap // 2


def _end_pad(idx: int, utts: list, duration: int, start_pad: int, end_pad: int, min_gap: int) -> int:
    orig_end = utts[idx]["end_time"]
    if idx == len(utts) - 1:
        return min(duration, orig_end + end_pad) if duration else orig_end + end_pad

    next_start = utts[idx + 1]["start_time"]
    gap = next_start - orig_end
    total = start_pad + end_pad

    if gap >= total + min_gap:
        return orig_end + end_pad
    if gap > min_gap:
        share = int((gap - min_gap) * end_pad / total)
        return orig_end + share
    return orig_end + gap // 2


def _apply_padding(utts: list, duration: int, start_pad: int, end_pad: int) -> list:
    if not utts:
        return utts

    min_gap = 50
    result = []
    for idx in range(len(utts)):
        new_start = _start_pad(idx, utts, start_pad, end_pad, min_gap)
        new_end = _end_pad(idx, utts, duration, start_pad, end_pad, min_gap)
        clamped_end = min(duration, new_end) if duration else new_end
        result.append({
            **utts[idx],
            "start_time": max(0, new_start),
            "end_time": clamped_end,
        })
    return result


_ASR_RESEGMENT_VERSION = 2
_MAX_DURATION_MS = 25_000
_CJK_MAX_CHARS = 220
_MAX_CHARS = 350
_MIN_PAUSE_MS = 350
_SENTENCE_ENDINGS = tuple(".!?。？！…")
_CLAUSE_ENDINGS = tuple(",，;；:：、—–")
_CLOSING_PUNCTUATION = "\"'”’」』》）】)]}"
_ABBREVIATIONS = {"mr.", "mrs.", "ms.", "dr.", "prof.", "sr.", "jr.", "st.", "vs.", "etc.", "e.g.", "i.e.", "u.s.", "u.k.", "a.m.", "p.m."}


def _compact(text: str) -> str:
    return "".join(text.split())


def _is_sentence_boundary(text: str, cjk: bool) -> bool:
    if not text.endswith(_SENTENCE_ENDINGS):
        return False
    if not cjk and text.endswith("."):
        token = text.rsplit(None, 1)[-1].lower()
        if token in _ABBREVIATIONS:
            return False
    return True


def _split_long_bucket(words: list[dict], max_chars: int) -> list[list[dict]]:
    chunks = []
    start = 0
    while start < len(words):
        low = words[start]["start_time"]
        high = words[start]["end_time"]
        chars = 0
        stop = start
        while stop < len(words):
            word = words[stop]
            next_low = min(low, word["start_time"])
            next_high = max(high, word["end_time"])
            next_chars = chars + word["size"]
            if stop > start and (
                next_high - next_low > _MAX_DURATION_MS
                or next_chars > max_chars
            ):
                break
            low, high, chars = next_low, next_high, next_chars
            stop += 1

        if stop < len(words):
            middle = start + max(1, (stop - start) // 2)
            cut = next(
                (
                    index
                    for index in range(stop, middle, -1)
                    if words[index - 1]["text"].rstrip()
                    .rstrip(_CLOSING_PUNCTUATION).rstrip()
                    .endswith(_CLAUSE_ENDINGS)
                ),
                None,
            )
            if cut is None:
                gap, cut = max(
                    (
                        words[index]["start_time"]
                        - words[index - 1]["end_time"],
                        index,
                    )
                    for index in range(start + 1, stop + 1)
                )
                if gap < _MIN_PAUSE_MS:
                    cut = stop
            stop = cut

        chunks.append(words[start:stop])
        start = stop
    return chunks


def _resegment_timed_words(
    utterances: list, raw_text: str, language: str, duration_ms: int
) -> list | None:
    """Port YouDub's word-boundary resegmentation without a Node/WASM dependency."""
    if not utterances:
        return None
    lang = (language or "en").strip().lower().replace("_", "-").split("-", 1)[0]
    cjk = lang in {"zh", "ja", "ko"}
    max_chars = _CJK_MAX_CHARS if cjk else _MAX_CHARS

    words = []
    leading_space = ""
    for segment in utterances:
        timed_words = segment.get("words") if isinstance(segment, dict) else None
        if not isinstance(timed_words, list) or not timed_words:
            return None
        for word in timed_words:
            text = word.get("text")
            start_ms = word.get("start_time")
            end_ms = word.get("end_time")
            if (
                not isinstance(text, str)
                or type(start_ms) is not int
                or type(end_ms) is not int
                or start_ms < 0
                or end_ms < start_ms
            ):
                return None
            if not text.strip():
                if words:
                    words[-1]["text"] += text
                    if not cjk:
                        words[-1]["size"] += len(text)
                else:
                    leading_space += text
                continue
            text = leading_space + text
            leading_space = ""
            words.append(
                {
                    "text": text,
                    "size": len(_compact(text)) if cjk else len(text),
                    "start_time": start_ms,
                    "end_time": end_ms,
                }
            )

    if not words:
        return None
    word_text = "".join(word["text"] for word in words)
    if raw_text and _compact(raw_text) != _compact(word_text):
        return None

    sentence_buckets = []
    current = []
    for index, word in enumerate(words):
        current.append(word)
        next_gap = (
            words[index + 1]["start_time"] - word["end_time"]
            if index + 1 < len(words)
            else 0
        )
        clean_text = (
            word["text"].rstrip().rstrip(_CLOSING_PUNCTUATION).rstrip()
        )
        if _is_sentence_boundary(clean_text, cjk) or next_gap >= _MIN_PAUSE_MS:
            sentence_buckets.append(current)
            current = []
    if current:
        sentence_buckets.append(current)

    buckets = [
        chunk
        for bucket in sentence_buckets
        for chunk in _split_long_bucket(bucket, max_chars)
    ]

    # A zero-duration word/cue cannot be expanded beyond the source audio end.
    # Attach it to its nearest neighbor instead of inventing a timestamp.
    index = 0
    while index < len(buckets) and len(buckets) > 1:
        start_ms = min(word["start_time"] for word in buckets[index])
        end_ms = max(word["end_time"] for word in buckets[index])
        if start_ms == end_ms:
            if index > 0:
                buckets[index - 1].extend(buckets.pop(index))
                index -= 1
            else:
                buckets[0].extend(buckets.pop(1))
            continue
        index += 1

    rebuilt = []
    previous_end = 0
    for bucket in buckets:
        raw_start = min(word["start_time"] for word in bucket)
        raw_end = max(word["end_time"] for word in bucket)
        start_ms = max(previous_end, raw_start)
        end_ms = min(duration_ms, raw_end) if duration_ms > 0 else raw_end
        bucket_words = [
            {
                "text": word["text"],
                "start_time": word["start_time"],
                "end_time": word["end_time"],
            }
            for word in bucket
        ]
        text = "".join(word["text"] for word in bucket).strip()
        if end_ms <= start_ms:
            if not rebuilt:
                return None
            rebuilt[-1]["text"] += text
            rebuilt[-1]["words"].extend(bucket_words)
            rebuilt[-1]["end_time"] = max(
                rebuilt[-1]["end_time"], end_ms
            )
            previous_end = rebuilt[-1]["end_time"]
            continue
        rebuilt.append(
            {
                "text": text,
                "start_time": start_ms,
                "end_time": end_ms,
                "words": bucket_words,
            }
        )
        previous_end = end_ms
    return rebuilt or None


def _normalize(utterances: list) -> list:
    return [
        {"text": u["text"].strip(), "start_time": u["start_time"], "end_time": u["end_time"]}
        for u in utterances if u.get("text", "").strip()
    ]


def fix_asr_sentences(asr_file: Path, session: Path,
                     start_pad: int = 100, end_pad: int = 300,
                     language: str = "en") -> Path:
    output_file = session / "metadata" / "asr_fixed.json"
    if output_file.exists():
        try:
            cached = json.loads(output_file.read_text(encoding="utf-8"))
            if cached.get("asr_resegment_version") == _ASR_RESEGMENT_VERSION:
                return output_file
        except (OSError, ValueError, AttributeError):
            pass

    data = json.loads(Path(asr_file).read_text(encoding="utf-8"))
    utterances = data["result"]["utterances"]
    duration = data.get("audio_info", {}).get("duration", 0)

    new_utts = _resegment_timed_words(
        utterances,
        data["result"].get("text", ""),
        language,
        duration,
    )
    if new_utts is None:
        new_utts = _normalize(utterances)
    if not new_utts:
        raise RuntimeError("ASR result has no utterances.")

    padded = _apply_padding(new_utts, duration, start_pad, end_pad)
    payload = {
        "asr_resegment_version": _ASR_RESEGMENT_VERSION,
        "audio_info": data.get("audio_info", {}),
        "result": {"text": data["result"].get("text", ""), "utterances": padded},
    }
    output_file.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    return output_file
