#!/usr/bin/env python3
"""Run the C subtitle worker with a real local Whisper model and generated speech."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-worker")
from native_media_pipeline import resident
import source_recovery_differential as f
from subtitle_external_tick import fixture, job, setting, sql, subtitle_dir


def run(root, db, model):
    env = dict(f.env_for(root, db), SUBTITLE_WHISPER_MODEL_DIR=str(model.parent),
               VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR=str(root / "openvino-cache"))
    for name in ("VIDEOROLL_V2_OPENVINO_RUNTIME", "VIDEOROLL_V2_SILERO_RUNTIME", "VIDEOROLL_C_INFERENCE"):
        if name in os.environ:
            env[name] = os.environ[name]
    setting("subtitle.auto_profile", {"translate_enabled": False, "youtube_subtitle_mode": "off",
                                      "auto_dub_p2": False, "auto_publish": False})
    setting("subtitle.asr", {"default_engine": "openvino", "default_model": model.name,
                            "openvino_device": os.environ.get("VIDEOROLL_C_TEST_OPENVINO_DEVICE", "CPU"),
                            "openvino_vad_enabled": True})
    setting("workflow.global_pause", {"paused": False})
    audio = root / "speech.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=320x180:d=15",
                    "-f", "lavfi", "-i", "flite=text=The green light is on. Please check the green light.,"
                    "adelay=400,apad=pad_dur=1", "-c:v", "libx264", "-threads", "1",
                    "-c:a", "aac", "-shortest", str(audio)], check=True, timeout=20)
    ids = fixture(root, audio)
    with resident(root, env, "subtitle-worker") as proc:
        deadline = time.monotonic() + 240
        while time.monotonic() < deadline:
            state, attempts, result, error = job(ids)
            if state == "succeeded":
                break
            assert proc.poll() is None and not error, (state, attempts, result, error)
            time.sleep(.25)
        else:
            raise AssertionError(f"OpenVINO subtitle job did not finish: {job(ids)!r}")
    assert attempts == 1 and not error and not result["no_speech"] and result["cues"] > 0, result
    srt = (root / result["srt_key"]).read_text()
    assert re.search(r"green\s+light", srt, re.I), srt
    assert (root / result["ass_key"]).is_file()
    checkpoint = json.loads((subtitle_dir(root, ids) / "work/asr-00000.json").read_text())
    assert checkpoint["cues"], checkpoint
    assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{ids[1]}' "
               "AND stage='render' AND state='pending'") == "1"
    print("PASS real OpenVINO Whisper subtitle worker, SRT/ASS, ASR checkpoint and render handoff", flush=True)


if __name__ == "__main__":
    model = Path(os.environ["VIDEOROLL_C_TEST_OPENVINO_MODEL"]).resolve(strict=True)
    assert (model / "generation_config.json").is_file(), model
    try:
        with tempfile.TemporaryDirectory(prefix="vr-asr-openvino-") as work:
            run(Path(work), f.initialize(), model)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
