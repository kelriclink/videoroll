from __future__ import annotations

import json

import pytest

from backend.app.adapters import asr_sentence_fixer


def _utt(text: str, start: int, end: int) -> dict:
    return {"text": text, "start_time": start, "end_time": end}


def _write_asr(tmp_path, utterances: list, duration: int = 10000, text: str = "") -> tuple:
    session = tmp_path / "session"
    (session / "metadata").mkdir(parents=True)
    asr_file = session / "metadata" / "asr.json"
    payload = {
        "audio_info": {"duration": duration},
        "result": {"text": text, "utterances": utterances},
    }
    asr_file.write_text(json.dumps(payload, ensure_ascii=False), encoding="utf-8")
    return asr_file, session


def test_fix_asr_sentences_passes_through_utterances(tmp_path):
    utts = [_utt("Hello world.", 100, 1200), _utt("How are you?", 1500, 2800)]
    asr_file, session = _write_asr(tmp_path, utts)

    fixed = asr_sentence_fixer.fix_asr_sentences(asr_file, session, start_pad=50, end_pad=100)
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert [u["text"] for u in out] == ["Hello world.", "How are you?"]


def test_fix_asr_sentences_drops_empty_text(tmp_path):
    utts = [_utt("Hello.", 0, 500), _utt("   ", 600, 800), _utt("World.", 900, 1500)]
    asr_file, session = _write_asr(tmp_path, utts)

    fixed = asr_sentence_fixer.fix_asr_sentences(asr_file, session)
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert [u["text"] for u in out] == ["Hello.", "World."]


def test_fix_asr_sentences_applies_padding_within_gap(tmp_path):
    utts = [_utt("a", 1000, 2000), _utt("b", 3000, 4000)]
    asr_file, session = _write_asr(tmp_path, utts, duration=5000)

    fixed = asr_sentence_fixer.fix_asr_sentences(asr_file, session, start_pad=100, end_pad=300)
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert out[0]["start_time"] == 900
    assert out[0]["end_time"] == 2300
    assert out[1]["start_time"] == 2900
    assert out[1]["end_time"] == 4300


def test_fix_asr_sentences_clamps_to_duration(tmp_path):
    utts = [_utt("only", 100, 4900)]
    asr_file, session = _write_asr(tmp_path, utts, duration=5000)

    fixed = asr_sentence_fixer.fix_asr_sentences(asr_file, session, start_pad=200, end_pad=500)
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert out[0]["start_time"] == 0  # 100 - 200 -> clamp 0
    assert out[0]["end_time"] == 5000


def test_fix_asr_sentences_raises_when_empty(tmp_path):
    asr_file, session = _write_asr(tmp_path, [_utt("  ", 0, 100)])

    with pytest.raises(RuntimeError):
        asr_sentence_fixer.fix_asr_sentences(asr_file, session)


def test_fix_asr_sentences_resegments_word_timed_sentences(tmp_path):
    utterance = {
        "text": "Hello world. How are you?",
        "start_time": 100,
        "end_time": 1800,
        "words": [
            {"text": " Hello", "start_time": 100, "end_time": 300},
            {"text": " world.", "start_time": 300, "end_time": 600},
            {"text": " How", "start_time": 900, "end_time": 1100},
            {"text": " are", "start_time": 1100, "end_time": 1300},
            {"text": " you?", "start_time": 1300, "end_time": 1600},
        ],
    }
    asr_file, session = _write_asr(
        tmp_path, [utterance], duration=2000, text=utterance["text"]
    )

    fixed = asr_sentence_fixer.fix_asr_sentences(
        asr_file, session, start_pad=0, end_pad=0, language="en"
    )
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert [item["text"] for item in out] == ["Hello world.", "How are you?"]
    assert [item["start_time"] for item in out] == [100, 900]
    assert [item["end_time"] for item in out] == [600, 1600]
    assert all(item["words"] for item in out)


def test_fix_asr_sentences_splits_long_cjk_only_at_word_boundaries(tmp_path):
    text = "中" * 230
    words = [
        {"text": "中", "start_time": index * 100, "end_time": (index + 1) * 100}
        for index in range(230)
    ]
    utterance = {
        "text": text, "start_time": 0, "end_time": 23000, "words": words,
    }
    asr_file, session = _write_asr(
        tmp_path, [utterance], duration=23000, text=text
    )

    fixed = asr_sentence_fixer.fix_asr_sentences(
        asr_file, session, start_pad=0, end_pad=0, language="zh"
    )
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert [len(item["text"]) for item in out] == [220, 10]
    assert [item["start_time"] for item in out] == [0, 22000]
    assert [item["end_time"] for item in out] == [22000, 23000]


def test_fix_asr_sentences_does_not_split_common_abbreviations(tmp_path):
    utterance = {
        "text": "Dr. Smith arrived. Go now.",
        "start_time": 100,
        "end_time": 1800,
        "words": [
            {"text": " Dr.", "start_time": 100, "end_time": 250},
            {"text": " Smith", "start_time": 250, "end_time": 500},
            {"text": " arrived.", "start_time": 500, "end_time": 900},
            {"text": " Go", "start_time": 1200, "end_time": 1400},
            {"text": " now.", "start_time": 1400, "end_time": 1600},
        ],
    }
    asr_file, session = _write_asr(
        tmp_path, [utterance], duration=2000, text=utterance["text"]
    )

    fixed = asr_sentence_fixer.fix_asr_sentences(
        asr_file, session, start_pad=0, end_pad=0, language="en"
    )
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]

    assert [item["text"] for item in out] == ["Dr. Smith arrived.", "Go now."]


def test_fix_asr_sentences_falls_back_when_word_text_does_not_match(tmp_path):
    utterance = {
        "text": "Whisper segment", "start_time": 100, "end_time": 500,
        "words": [{"text": " other", "start_time": 100, "end_time": 500}],
    }
    asr_file, session = _write_asr(
        tmp_path, [utterance], duration=1000, text="Whisper segment"
    )

    fixed = asr_sentence_fixer.fix_asr_sentences(
        asr_file, session, start_pad=0, end_pad=0
    )
    out = json.loads(fixed.read_text(encoding="utf-8"))["result"]["utterances"]
    assert [item["text"] for item in out] == ["Whisper segment"]


def test_fix_asr_sentences_reuses_versioned_cache(tmp_path):
    utts = [_utt("hi", 0, 500)]
    asr_file, session = _write_asr(tmp_path, utts)

    first = asr_sentence_fixer.fix_asr_sentences(asr_file, session)
    first.write_text(
        json.dumps({"asr_resegment_version": 2, "already": True}),
        encoding="utf-8",
    )
    second = asr_sentence_fixer.fix_asr_sentences(asr_file, session)

    assert json.loads(second.read_text(encoding="utf-8")) == {
        "asr_resegment_version": 2, "already": True
    }


def test_fix_asr_sentences_invalidates_pre_resegment_cache(tmp_path):
    utts = [_utt("hi", 0, 500)]
    asr_file, session = _write_asr(tmp_path, utts)

    first = asr_sentence_fixer.fix_asr_sentences(asr_file, session)
    first.write_text('{"old_cache": true}', encoding="utf-8")
    second = asr_sentence_fixer.fix_asr_sentences(asr_file, session)

    assert json.loads(second.read_text(encoding="utf-8"))["asr_resegment_version"] == 2
