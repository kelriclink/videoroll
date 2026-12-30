#!/usr/bin/env python3
"""Sequential CPU render comparison using the existing disposable DB fixture."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time


PROFILE = {"burn_in": True, "soft_sub": False, "use_intel_gpu": False,
           "video_codec": "h264", "video_crf": 20, "video_preset": "veryfast"}
WIDTH, HEIGHT, FPS, SECONDS = 360, 640, 25, 3
METRICS = {"encoder": "libx264", "pipeline": "cpu-ass-software-encoder-fallback",
           "decode_mode": "software", "subtitle_overlay_mode": "cpu-libass"}


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def binary_info(path):
    with path.open("rb") as source:
        return {"path": str(path), "sha256": hashlib.file_digest(source, "sha256").hexdigest()}


def tool_output(*args, timeout=30):
    return subprocess.check_output(args, timeout=timeout)


def sample(command, env):
    """Measure one command with wait4, not a process-wide cumulative RSS."""
    def timed_out(_signum, _frame):
        raise TimeoutError("render command timed out after 60 seconds")

    with tempfile.TemporaryFile() as log:
        old_handler = signal.signal(signal.SIGALRM, timed_out)
        started = time.perf_counter()
        try:
            with subprocess.Popen(command, env=env, stdout=log, stderr=log,
                                  start_new_session=True) as child:
                try:
                    signal.setitimer(signal.ITIMER_REAL, 60)
                    _, status, usage = os.wait4(child.pid, 0)
                    elapsed = time.perf_counter() - started
                    child.returncode = os.waitstatus_to_exitcode(status)
                except TimeoutError:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()
                    raise
                finally:
                    signal.setitimer(signal.ITIMER_REAL, 0)
            log.seek(0, os.SEEK_END)
            log.seek(max(0, log.tell() - 4000))
            output = log.read().decode(errors="replace").strip()
        finally:
            signal.signal(signal.SIGALRM, old_handler)
    check(child.returncode == 0, f"{command[1]} exited {child.returncode}: {output}")
    if command[1] == "render-local-tick":
        check(output == "rendered", f"C did not commit a render: {output}")
    return {"wall_s": elapsed, "wait4_maxrss_kib": usage.ru_maxrss,
            "cpu_user_s": usage.ru_utime, "cpu_system_s": usage.ru_stime}


def summary(samples):
    walls = sorted(s["wall_s"] for s in samples)
    return {"samples": samples, "wall_s_min": walls[0],
            "wall_s_p50": statistics.median(walls), "wall_s_p95": walls[math.ceil(.95 * len(walls)) - 1],
            "wall_s_max": walls[-1], "renders_per_s": len(walls) / sum(walls),
            "input_frames_per_s": len(walls) * FPS * SECONDS / sum(walls),
            "max_wait4_rss_kib": max(s["wait4_maxrss_kib"] for s in samples)}


def probe(ffprobe, path):
    return json.loads(tool_output(ffprobe, "-v", "error", "-show_entries",
                                  "stream=codec_type,codec_name,width,height,pix_fmt,avg_frame_rate:format=duration",
                                  "-of", "json", str(path)))


def audio_digest(ffmpeg, path):
    return tool_output(ffmpeg, "-v", "error", "-i", str(path), "-map", "0:a:0",
                       "-f", "hash", "-hash", "sha256", "-").decode().strip()


def signature(ffmpeg, ffprobe, path, prepared, source, source_audio):
    media = probe(ffprobe, path)
    streams = media["streams"]
    check([s["codec_type"] for s in streams] == ["video", "audio"], "expected only video and audio")
    video, audio = streams
    check((video["codec_name"], video["width"], video["height"], video["avg_frame_rate"]) ==
          ("h264", WIDTH, HEIGHT, f"{FPS}/1") and audio["codec_name"] == "aac", media)
    check(abs(float(media["format"]["duration"]) - SECONDS) <= 1 / FPS, media)
    frames = tool_output(ffmpeg, "-v", "error", "-i", str(path), "-map", "0:v:0",
                         "-threads", "1", "-f", "framemd5", "-")
    count = sum(not line.startswith(b"#") for line in frames.splitlines())
    check(count == FPS * SECONDS, f"unexpected decoded frame count: {count}")
    audio_hash = audio_digest(ffmpeg, path)
    check(audio_hash == source_audio, "decoded audio differs from the input")
    return {"probe": media, "video_framemd5_sha256": digest(frames), "video_frames": count,
            "decoded_audio": audio_hash, "ass_sha256": digest(prepared.read_bytes()),
            "input_video_sha256": source}


def run(args, cpus):
    # Helpers import binary paths eagerly and one of them changes RUST_TEST_BINARY.
    sys.dont_write_bytecode = True
    os.environ["VIDEOROLL_C_TEST_BINARY"] = str(args.c_binary)
    os.environ["VIDEOROLL_RUST_TEST_BINARY"] = str(args.rust_binary)
    import source_recovery_differential as fixture
    from render_local_differential import receipt, seed, setting

    check(sys.flags.optimize == 0, "do not use -O: existing fixture assertions must remain enabled")
    ffmpeg = str(Path(shutil.which("ffmpeg") or "/nonexistent/ffmpeg").resolve(strict=True))
    ffprobe = str(Path(shutil.which("ffprobe") or "/nonexistent/ffprobe").resolve(strict=True))
    versions = {Path(p).name: tool_output(p, "-version").decode().splitlines()[0] for p in (ffmpeg, ffprobe)}
    result = {"schema_version": 1, "scope": "sequential scoped local render CLI including startup and receipt commit",
              "excludes": ["DB startup/migrations", "fixture seeding", "warmup", "output validation",
                           "DB server RSS", "resident workers", "queue wait", "upstream/downstream media stages"],
              "rss_scope": "Linux wait4 peak for the reaped worker including accounted descendants; not a sum or a separate FFmpeg measurement",
              "cache_policy": "alternating order; fresh jobs/outputs; shared input inode, normal page/font caches; no cache drop",
              "environment": {"os": platform.platform(), "python": platform.python_version(), "cpu_affinity": cpus,
                              "ffmpeg_threads": "automatic within affinity, unchanged worker arguments",
                              "ffmpeg": ffmpeg, "ffprobe": ffprobe, "versions": versions,
                              "rust_binary": binary_info(args.rust_binary), "c_binary": binary_info(args.c_binary)},
              "workload": {"width": WIDTH, "height": HEIGHT, "fps": FPS, "duration_s": SECONDS,
                           "input": "lavfi testsrc2/MPEG-4 video and 440 Hz sine/AAC audio",
                           "subtitles": "fixed bilingual checkpoint fixture -> generated ASS", "profile": PROFILE},
              "warmups_per_engine": args.warmups, "iterations_per_engine": args.iterations}
    measurements = {"rust": [], "c": []}
    expected = None
    try:
        with tempfile.TemporaryDirectory(prefix="vr-cpu-render-baseline-") as work:
            root = Path(work)
            env = dict(fixture.env_for(root, fixture.initialize()), VIDEOROLL_V2_RENDER_GPU_AUTO="false",
                       VIDEOROLL_V2_FFMPEG=ffmpeg, VIDEOROLL_V2_FFPROBE=ffprobe, LC_ALL="C.UTF-8")
            setting("subtitle.auto_profile", dict(PROFILE, auto_dub_p2=False, auto_publish=False))
            setting("workflow.global_pause", {"paused": False})
            raw = root / "sample.mp4"
            tool_output(ffmpeg, "-v", "error", "-f", "lavfi", "-i",
                        f"testsrc2=s={WIDTH}x{HEIGHT}:r={FPS}:d={SECONDS}", "-f", "lavfi", "-i",
                        f"sine=frequency=440:duration={SECONDS}", "-threads", "1", "-c:v", "mpeg4",
                        "-c:a", "aac", "-shortest", str(raw))
            source = digest(raw.read_bytes())
            source_audio = audio_digest(ffmpeg, raw)
            for idx in range(args.warmups + args.iterations):
                for engine in (("rust", "c") if idx % 2 == 0 else ("c", "rust")):
                    entry = seed(root, env, raw, {"render": PROFILE}, export=True)
                    task, workflow, _ = entry["ids"]
                    command = ([str(args.c_binary), "render-local-tick", task, workflow] if engine == "c" else
                               [str(args.rust_binary), "trial-worker", "--task", task, "--workflow", workflow])
                    measurement = sample(command, env)
                    data, path = receipt(entry)
                    metrics = data["render_metrics"]
                    check(not metrics.get("gpu_requested") and all(metrics.get(k) == v for k, v in METRICS.items()),
                          f"{engine}: unexpected render route: {metrics}")
                    actual = signature(ffmpeg, ffprobe, path, root / entry["prepared"], source, source_audio)
                    if expected is None:
                        expected = actual
                    check(actual == expected, f"{engine} iteration {idx + 1}: output mismatch: {actual} != {expected}")
                    measurement["output_bytes"] = path.stat().st_size
                    measurement["reported_transcode_s"] = metrics.get("transcode_seconds")
                    if idx >= args.warmups:
                        measurements[engine].append(measurement)
                    print(f"{engine} pair {idx + 1}: {measurement["wall_s"]:.3f}s (validated)", file=sys.stderr)
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True, stdout=subprocess.DEVNULL)
    result["output_consistency"] = {"all_samples_match": True, "signature": expected, "checked_route": METRICS}
    result["engines"] = {name: summary(values) for name, values in measurements.items()}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rust-binary", type=Path, required=True)
    parser.add_argument("--c-binary", type=Path, required=True)
    parser.add_argument("--iterations", type=int, default=5, help="measured pairs (1 to 30)")
    parser.add_argument("--warmups", type=int, default=1, help="excluded warmup pairs (0 to 10)")
    parser.add_argument("--cpu-count", type=int, default=1, help="pin to this many of the current allowed CPUs")
    args = parser.parse_args()
    if not 1 <= args.iterations <= 30 or not 0 <= args.warmups <= 10:
        parser.error("iterations must be 1–30 and warmups 0–10")
    for name in ("rust_binary", "c_binary"):
        path = getattr(args, name).resolve()
        if not path.is_file() or not os.access(path, os.X_OK):
            parser.error(f"not an executable file: {path}")
        setattr(args, name, path)
    cpus = sorted(os.sched_getaffinity(0))
    if not 1 <= args.cpu_count <= len(cpus):
        parser.error(f"cpu count must be 1–{len(cpus)}")
    cpus = cpus[:args.cpu_count]
    os.sched_setaffinity(0, cpus)
    print(json.dumps(run(args, cpus), indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
