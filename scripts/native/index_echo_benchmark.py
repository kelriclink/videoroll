#!/usr/bin/env python3
"""Acceptance/benchmark for a running local Index-Echo HTTP service.
No production DB operations; writes only to the requested output directory.
"""
import argparse
import base64
import json
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import requests
from index_echo_bridge import checked_audio


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--url", default="http://127.0.0.1:8094")
    p.add_argument("--output-dir", required=True, type=Path)
    p.add_argument("--workers", type=int, choices=(1, 2, 3, 4), default=1,
                   help="Concurrent HTTP requests, not native GPU batch inference")
    p.add_argument("--expect-revision", help="Require this immutable model revision")
    p.add_argument("--seed", type=int, default=42)
    p.add_argument("--expect-quality-protocol", type=int)
    p.add_argument("samples", nargs="+", type=Path)
    a = p.parse_args()
    a.output_dir.mkdir(parents=True, exist_ok=True)
    before = requests.get(a.url + "/healthz", timeout=10)
    before.raise_for_status()
    before_value = before.json()
    revision = before_value.get("model_revision")
    if not before_value.get("ok") or not revision or (a.expect_revision and revision != a.expect_revision):
        raise RuntimeError("unexpected model service revision")
    if a.expect_quality_protocol is not None and before_value.get("quality_protocol") != a.expect_quality_protocol:
        raise RuntimeError("unexpected model quality protocol")
    import soundfile as sf

    def sample_one(item):
        i, sample = item
        info = sf.info(sample)
        seconds = info.frames / info.samplerate
        started = time.monotonic()
        with sample.open("rb") as f:
            response = requests.post(a.url + "/s2st",
                                     files={"file": (sample.name, f, "audio/wav")},
                                     data={"lang": "zh"}, headers={"x-videoroll-echo-seed":str(a.seed)}, timeout=900)
        wall = time.monotonic() - started
        response.raise_for_status()
        value = response.json()
        value["_wav_bytes"] = base64.b64decode(value.pop("audio_b64"), validate=True)
        wav = checked_audio(value)
        path = a.output_dir / f"{i:02d}-{sample.stem}.zh.wav"
        path.write_bytes(wav)
        out = sf.info(path)
        return {"sample": str(sample), "source_seconds": seconds,
                "output_seconds": out.frames / out.samplerate,
                "wall_seconds": wall, "rtf": wall / seconds,
                "source_text": value.get("zh"), "translation": value.get("text"),
                "hit_eos": value.get("hit_eos"), "seed": a.seed, "output": str(path)}

    started = time.monotonic()
    if a.workers == 1:
        results = [sample_one(item) for item in enumerate(a.samples)]
    else:
        with ThreadPoolExecutor(max_workers=a.workers) as pool:
            results = list(pool.map(sample_one, enumerate(a.samples)))
    wall = time.monotonic() - started
    after = requests.get(a.url + "/healthz", timeout=10)
    after.raise_for_status()
    after_value = after.json()
    if not after_value.get("ok") or after_value.get("model_revision") != revision:
        raise RuntimeError("model revision changed during benchmark")
    for result in results:
        print(json.dumps(result, ensure_ascii=False), flush=True)
    summary = {"workers": a.workers, "wall_seconds": wall,
               "total_source_seconds": sum(r["source_seconds"] for r in results)}
    summary["aggregate_rtf"] = wall / summary["total_source_seconds"]
    print(json.dumps(summary, ensure_ascii=False), flush=True)
    (a.output_dir / "benchmark.json").write_text(json.dumps(
        {"before": before_value, "after": after_value, "summary": summary, "samples": results},
        ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
