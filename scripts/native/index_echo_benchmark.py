#!/usr/bin/env python3
"""Acceptance/benchmark for a running local Index-Echo HTTP service.
No production DB operations; writes only to the requested output directory.
"""
import argparse
import base64
import json
import time
from pathlib import Path

import requests
from index_echo_bridge import checked_audio


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--url", default="http://127.0.0.1:8094")
    p.add_argument("--output-dir", required=True, type=Path)
    p.add_argument("samples", nargs="+", type=Path)
    a = p.parse_args()
    a.output_dir.mkdir(parents=True, exist_ok=True)
    before = requests.get(a.url + "/healthz", timeout=10)
    before.raise_for_status()
    results = []
    import soundfile as sf
    for i, sample in enumerate(a.samples):
        info = sf.info(sample)
        seconds = info.frames / info.samplerate
        started = time.monotonic()
        with sample.open("rb") as f:
            response = requests.post(a.url + "/s2st",
                                     files={"file": (sample.name, f, "audio/wav")},
                                     data={"lang": "zh"}, timeout=900)
        wall = time.monotonic() - started
        response.raise_for_status()
        value = response.json()
        value["_wav_bytes"] = base64.b64decode(value.pop("audio_b64"), validate=True)
        wav = checked_audio(value)
        path = a.output_dir / f"{i:02d}-{sample.stem}.zh.wav"
        path.write_bytes(wav)
        out = sf.info(path)
        results.append({"sample": str(sample), "source_seconds": seconds,
                        "output_seconds": out.frames / out.samplerate,
                        "wall_seconds": wall, "rtf": wall / seconds,
                        "source_text": value.get("zh"), "translation": value.get("text"),
                        "hit_eos": value.get("hit_eos"), "output": str(path)})
        print(json.dumps(results[-1], ensure_ascii=False), flush=True)
    after = requests.get(a.url + "/healthz", timeout=10)
    after.raise_for_status()
    (a.output_dir / "benchmark.json").write_text(json.dumps(
        {"before": before.json(), "after": after.json(), "samples": results},
        ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
