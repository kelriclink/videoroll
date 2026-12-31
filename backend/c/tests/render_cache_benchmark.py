#!/usr/bin/env python3
"""Real VAAPI event-cache build benchmark; pass an optional pre-change C binary.

Set VIDEOROLL_C_TEST_BINARY and VIDEOROLL_C_TEST_VAAPI_DEVICE as for
render_local_differential.py. Requires the same disposable PostgreSQL image.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/bin/false")
import native_subtitle_snapshot_differential as snapshot
from render_local_differential import f, receipt, seed, setting


def run(root, env, binary, baseline, states):
    # One second per state. Repeat the first 24 textures after the unique
    # ones, crossing several batch boundaries without adjacent duplicates.
    cues = [{"start_ms": i * 1000, "end_ms": (i + 1) * 1000, "text": f"Cue {i % (states - 24):04}"}
            for i in range(states)]
    meta = snapshot.snapshot(False)
    meta.update(source=cues, translated=cues, render_display=cues)
    meta["subtitle_quality"].update(segment_count=len(cues), source_segment_count=len(cues),
                                    translation_segment_count=len(cues))
    meta["readability"].update(input_segments=len(cues), output_segments=len(cues))
    stamp = lambda i: f"{i // 3600:02}:{i // 60 % 60:02}:{i % 60:02},000"
    srt = "".join(f"{i+1}\n{stamp(i)} --> {stamp(i+1)}\n{cue['text']}\n\n" for i, cue in enumerate(cues))
    with patch.object(snapshot, "snapshot", return_value=meta), patch.object(snapshot, "SRT", srt.encode()):
        x = seed(root, env, root / "long.mp4", {"render": {"use_intel_gpu": True}}, export=False)
    log = root / x["render"]
    proc = subprocess.run([str(binary), "render-local-tick", *x["ids"][:2]],
                          env=dict(env, CACHE_LOG=str(log)), capture_output=True, text=True, timeout=600)
    assert proc.returncode == 0 and proc.stdout.strip() == "rendered", proc
    metrics = receipt(x)[0]["render_metrics"]
    assert metrics["subtitle_overlay_mode"] == "event-vfr", metrics
    assert metrics["subtitle_event_cache_states"] == states, metrics
    assert metrics["subtitle_event_cache_unique_textures"] == states - 24, metrics
    batches = [int(n) for n in log.read_text().splitlines()]
    size = 16 if baseline else 256
    assert batches == [min(size, states - i) for i in range(0, states, size)], batches
    secs = metrics["subtitle_event_cache_build_seconds"]
    print(f"{binary}: {states} states, {states - 24} textures, {len(batches)} raster processes + 1 blank, "
          f"peak batch {max(batches)}, {secs:.3f}s", flush=True)
    return metrics["subtitle_event_cache_bytes"]


def main(root):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", nargs="?")
    parser.add_argument("--states", type=int, default=1024)
    args = parser.parse_args()
    if not 1000 <= args.states <= 5000:
        parser.error("expected 1000 to 5000 states")
    env = dict(f.env_for(root, f.initialize()), INTEL_GPU_RENDER_DEVICE=os.environ["VIDEOROLL_C_TEST_VAAPI_DEVICE"])
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 16, "video_preset": "veryfast"})
    setting("workflow.global_pause", {"paused": False})
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"color=s=360x640:d={args.states}:r=25",
                    "-threads", "2", "-c:v", "libx264", "-preset", "ultrafast", str(root / "long.mp4")],
                   check=True, timeout=90)
    wrapper = root / "count-ffmpeg"
    wrapper.write_text("""#!/bin/sh
case "$*" in
  *clock.ffconcat*)
    awk '/^file / { n++ } END { print n }' /proc/self/fd/7/clock.ffconcat >> "$CACHE_LOG" ;;
esac
exec ffmpeg "$@"
""")
    wrapper.chmod(0o700)
    env["VIDEOROLL_V2_FFMPEG"] = str(wrapper)
    before = run(root, env, args.baseline, True, args.states) if args.baseline else None
    after = run(root, env, f.C, False, args.states)
    assert before is None or before == after, (before, after)


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-cache-bench-") as work:
            main(Path(work))
    finally:
        if f.created:
            f.sh("docker", "rm", "-f", f.CONTAINER)
