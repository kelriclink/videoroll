#!/usr/bin/env python3
"""Compare local Rust and C render jobs with disposable PostgreSQL and real FFmpeg."""
import fcntl
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import time

if __name__ == "__main__" and sys.argv[1:] == ["--ass-cache-only"]:
    os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/bin/false")

import source_recovery_differential as f
from native_subtitle_snapshot_differential import hash_, setting, sql
from render_dispatch_differential import job_state, seed


def c_tick(env, x, expected="rendered"):
    run = subprocess.run([str(f.C), "render-local-tick", *x["ids"][:2]],
                         env=env, capture_output=True, text=True, timeout=45)
    if expected is None:
        assert run.returncode == 1, run
        return run.stderr
    assert run.returncode == 0 and run.stdout.strip() == expected, run


def rust_tick(env, x):
    task, workflow, _ = x["ids"]
    run = subprocess.run([str(f.RUST), "trial-worker", "--task", task, "--workflow", workflow],
                         env=env, capture_output=True, text=True, timeout=50)
    assert run.returncode == 0, run
    assert job_state(x)[0] == "succeeded", (job_state(x), run)


def receipt(x, next_stage=None):
    task, workflow, _ = x["ids"]
    job = x["render"]
    assert job_state(x) == ["succeeded", 1, None, None, None, None], job_state(x)
    result = json.loads(sql(f"SELECT result::text FROM vr2_jobs WHERE id='{job}'"))
    event = json.loads(sql(f"SELECT details::text FROM workflow_events WHERE job_id='{job}' AND kind='job.succeeded'"))
    assert event == {"stage": "render", "result": result}, event
    key = result["storage_key"]
    path = x["root"] / key
    data = path.read_bytes()
    assert result["sha256"] == hash_(data) and result["size_bytes"] == len(data)
    assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_final' AND storage_key={f.literal(key)} "
               f"AND sha256='{result['sha256']}' AND size_bytes={len(data)}") == "1"
    assert sql(f"SELECT count(*) FROM storage_objects o JOIN storage_object_refs r USING(storage_key) "
               f"WHERE r.owner_id='{workflow}' AND r.role='video_final' AND r.owner_type='workflow' AND "
               f"o.state='live' AND o.storage_key={f.literal(key)} AND o.checksum_sha256='{result['sha256']}'") == "1"
    if next_stage:
        assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{workflow}'") == next_stage
        assert sql(f"SELECT state||':'||max_attempts FROM vr2_jobs WHERE workflow_id='{workflow}' AND stage='{next_stage}'") == (
            "pending:1" if next_stage == "publish" else "pending:5")
        assert sql(f"SELECT status FROM tasks WHERE id='{task}'") == "rendered"
    return result, path


def media(path):
    probe = json.loads(f.sh("ffprobe", "-v", "error", "-show_entries",
                           "stream=codec_name,codec_type,pix_fmt,width,height:stream_tags=language", "-of", "json", str(path)))
    frames = f.sh("ffmpeg", "-v", "error", "-i", str(path), "-map", "0:v:0", "-threads", "1", "-f", "framemd5", "-")
    audio = f.sh("ffmpeg", "-v", "error", "-i", str(path), "-map", "0:a:0", "-f", "md5", "-")
    return probe, frames, audio


def pair(root, env, raw, name, config, export, suffix, next_stage="dubbing"):
    left = seed(root, env, raw, config, export)
    rust_tick(env, left)
    right = seed(root, env, raw, config, export)
    c_tick(env, right)
    rust, rust_file = receipt(left)
    c, c_file = receipt(right, next_stage)
    if suffix:
        assert rust["storage_key"].endswith(left["render"] + suffix), rust
        assert c["storage_key"].endswith(right["render"] + suffix), c
    else:
        assert rust["storage_key"] == left["raw"] and c["storage_key"] == right["raw"]
        assert "render_metrics" not in rust and "render_metrics" not in c
    expected, actual = media(rust_file), media(c_file)
    assert expected == actual, (name, expected[0], actual[0], expected[2], actual[2],
        next(((a, b) for a, b in zip(expected[1].splitlines(), actual[1].splitlines()) if a != b), None),
        rust.get("render_metrics"), c.get("render_metrics"))
    if suffix == ".mkv":
        assert any(s.get("codec_name") == "subrip" and s.get("tags", {}).get("language") == "chi"
                   for s in actual[0]["streams"])
        assert f.sh("ffmpeg", "-v", "error", "-i", str(c_file), "-map", "0:s:0", "-f", "srt", "-") == (
            f.sh("ffmpeg", "-v", "error", "-i", str(rust_file), "-map", "0:s:0", "-f", "srt", "-"))
    if suffix == "-layout-v2.mp4":
        assert (root / left["prepared"]).read_bytes() == (root / right["prepared"]).read_bytes()
        c_bytes = c_file.read_bytes()
        assert c_bytes.index(b"moov") < c_bytes.index(b"mdat"), "faststart was omitted"
    if suffix:
        for field in ("encoder", "pipeline", "subtitle_overlay_mode", "output_video_bitrate"):
            assert rust["render_metrics"][field] == c["render_metrics"][field], (field, rust, c)
    c_tick(env, right, "idle")
    assert receipt(right, next_stage)[0] == c
    print("PASS", name, "Rust/C decode, audio, output layout, receipt and replay")


def latest_registered(root, env, raw):
    for index, kind in enumerate(('video_raw', 'subtitle_srt', 'subtitle_ass', 'video_final')):
        final = kind == 'video_final'
        x = seed(root, env, raw, {'render': {'burn_in': not final, 'soft_sub': False}})
        task, workflow, _ = x['ids']
        # Simulate a historical task without a per-generation subtitle receipt.
        sql(f"UPDATE vr2_jobs SET result='{{}}' WHERE workflow_id='{workflow}' AND stage='subtitle'")
        if final:
            old = f'final/{task}/old.mp4'
            (root / old).parent.mkdir(parents=True, exist_ok=True)
            (root / old).hardlink_to(raw)
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES "
                f"(gen_random_uuid(),'{task}','video_final','{old}','{hash_(raw.read_bytes())}',{raw.stat().st_size})")
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='{kind}'") == '1'
        # Same timestamp: larger UUID wins even though the older file is readable.
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at) "
            f"SELECT 'ffffffff-ffff-ffff-ffff-fffffffffff{index}',"
            f"task_id,kind,storage_key||'.missing',sha256,size_bytes,created_at FROM assets "
            f"WHERE task_id='{task}' AND kind='{kind}'")
        if final:
            c_tick(env, x)
            assert receipt(x)[0]['storage_key'] == x['raw']
        else:
            diagnostic = c_tick(env, x, None)
            assert 'file' in diagnostic.lower() or 'storage' in diagnostic.lower(), diagnostic
            assert job_state(x)[0] != 'succeeded'
            assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_final'") == '0'
            setting('workflow.global_pause', {'paused': False})
        print('PASS no older registered asset fallback:', kind)


def recovery(root, env, raw):
    x = seed(root, env, raw)
    task, workflow, _ = x["ids"]
    job = x["render"]
    setting("workflow.global_pause", {"paused": True})
    c_tick(env, x, "idle")
    assert job_state(x) == ["pending", 0, None, None, None, None]
    setting("workflow.global_pause", {"paused": False})
    sql(f"UPDATE vr2_jobs SET state='running',lease_token=gen_random_uuid(),lease_until=now()-interval '1 sec' WHERE id='{job}'")
    c_tick(env, x)
    receipt(x, "dubbing")
    assert sql(f"SELECT details->>'previous_state' FROM workflow_events WHERE job_id='{job}' AND kind='job.claimed'") == "running"
    print("PASS local global pause and expired lease recovery")

    y = seed(root, env, raw)
    ytask, _, _ = y["ids"]
    yjob = y["render"]
    sql("CREATE FUNCTION isolated_render_abort() RETURNS trigger LANGUAGE plpgsql AS $$ "
        f"BEGIN IF NEW.job_id='{yjob}'::uuid AND NEW.kind='job.succeeded' THEN RAISE EXCEPTION 'isolated render fault'; "
        "END IF; RETURN NEW; END $$; CREATE TRIGGER isolated_render_abort BEFORE INSERT ON workflow_events "
        "FOR EACH ROW EXECUTE FUNCTION isolated_render_abort()")
    c_tick(env, y, None)
    # A confirmed SQL rollback returns this lease without consuming an
    # attempt (render_dispatch.c::return_job); no expired lease is needed.
    assert job_state(y) == ["pending", 0, None, None, None, None], job_state(y)
    assert sql(f"SELECT count(*) FROM assets WHERE task_id='{ytask}' AND kind='video_final'") == "0"
    assert not (root / y["prepared"]).exists()
    assert not (root / f"v2/render/{ytask}/{yjob}-layout-v2.mp4").exists()
    assert not list(root.rglob(".vr-new-*"))
    sql("DROP TRIGGER isolated_render_abort ON workflow_events; DROP FUNCTION isolated_render_abort(); "
        f"UPDATE vr2_jobs SET available_at=now() WHERE id='{yjob}'")
    c_tick(env, y)
    receipt(y, "dubbing")
    print("PASS local failed commit removes uncommitted files and permits recovery")


def corrupt_cache(root, env, raw):
    for mode in ("empty", "truncated", "no-srt", "hard-with-ass"):
        soft = mode != "hard-with-ass"
        render = {"burn_in": not soft, "soft_sub": soft}
        x = seed(root, env, raw, {"render": render}, True)
        task = x["ids"][0]
        suffix = ".mkv" if soft else "-layout-v2.mp4"
        poisoned = root / f"v2/render/{task}/{x['render']}{suffix}"
        poisoned.parent.mkdir(parents=True, exist_ok=True)
        if mode == "no-srt":
            f.sh("ffmpeg", "-v", "error", "-i", str(raw), "-map", "0:v:0", "-c", "copy", str(poisoned))
        else:
            poisoned.write_bytes(b"" if mode == "empty" else b"truncated media")
        before = poisoned.read_bytes()
        if not soft:
            original = seed(root, env, raw, {"render": render}, True)
            c_tick(env, original)
            prepared = root / x["prepared"]
            prepared.parent.mkdir(parents=True, exist_ok=True)
            prepared.write_bytes((root / original["prepared"]).read_bytes())
        c_tick(env, x)
        result, output = receipt(x, "dubbing")
        assert output != poisoned and poisoned.read_bytes() == before and not result.get("reused")
        assert f"{x['render']}{'' if soft else '-layout-v2'}-recovery-" in output.name
        if soft:
            assert any(s.get("codec_name") == "subrip" for s in media(output)[0]["streams"])
        else:
            assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='subtitle_ass' "
                       f"AND storage_key={f.literal(x['prepared'])}") == "1"
        c_tick(env, x, "idle")
        assert receipt(x)[0] == result
    print("PASS local cache recovery: empty, truncated, MKV without SRT, exact orphaned ASS")


def gpu_media(path, raw):
    original, actual = media(raw), media(path)
    assert actual[0] == original[0], (actual[0], original[0])
    assert actual[2] == original[2], (actual[2], original[2])
    a = [line.rsplit(",", 1)[0] for line in actual[1].splitlines() if not line.startswith("#")]
    b = [line.rsplit(",", 1)[0] for line in original[1].splitlines() if not line.startswith("#")]
    assert a == b and a, "video timestamps or frame dimensions changed"
    frame = ["ffmpeg", "-v", "error", "-ss", "0.6", "-i", str(path), "-map", "0:v:0",
             "-frames:v", "1", "-pix_fmt", "gray", "-threads", "1", "-f", "rawvideo", "-"]
    with_subtitle = subprocess.check_output(frame, timeout=15)
    frame[6] = str(raw)
    without = subprocess.check_output(frame, timeout=15)
    assert len(with_subtitle) == len(without) == 360 * 640
    # Count pixels in the lower third that are white only with subtitles.
    assert sum(a >= 220 and b < 160 for a, b in zip(with_subtitle[360*420:], without[360*420:])) > 100


def wait_for(predicate, process, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and process.poll() is None:
        if predicate():
            return
        time.sleep(.1)
    raise AssertionError("render did not reach the expected waiting state")


def hardware(root, env, raw, device):
    dev = Path(device)
    assert stat.S_ISCHR(dev.stat().st_mode), device
    explicit = {"render": {"use_intel_gpu": True}}
    missing = seed(root, env, raw, explicit)
    c_tick(dict(env, INTEL_GPU_RENDER_DEVICE="/dev/dri/renderD999999"), missing)
    fallback, _ = receipt(missing, "dubbing")
    assert fallback["render_metrics"]["encoder"] == "libx264", fallback
    assert fallback["render_metrics"]["gpu_requested"] and fallback["render_metrics"]["gpu_fallback_reason"]
    print("PASS explicit GPU request with missing device falls back to CPU")

    gpu_env = dict(env, INTEL_GPU_RENDER_DEVICE=device, VIDEOROLL_V2_RENDER_SLOTS="1")
    h264 = root / "gpu-sample.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-i", str(raw), "-threads", "1", "-c:v", "libx264",
                    "-preset", "veryfast", "-c:a", "copy", str(h264)], check=True, timeout=15)
    left = seed(root, env, h264, explicit)
    right = seed(root, env, h264, explicit)
    rust_tick(gpu_env, left)
    c_tick(gpu_env, right)
    r, r_file = receipt(left)
    c, c_file = receipt(right, "dubbing")
    for result, out in ((r, r_file), (c, c_file)):
        metrics = result["render_metrics"]
        assert metrics["encoder"] == "h264_vaapi" and metrics["decode_mode"] == "vaapi", metrics
        assert metrics["gpu_device"] == device and metrics["video_rate_control"] == "CQP", metrics
        gpu_media(out, h264)
    metrics = c["render_metrics"]
    if os.environ.get("VIDEOROLL_C_TEST_REQUIRE_VAAPI_OVERLAY") == "1":
        assert metrics["pipeline"] == "vaapi-overlay" and metrics["subtitle_overlay_mode"] == "live-band", metrics
    assert (root / left["prepared"]).read_bytes() == (root / right["prepared"]).read_bytes()
    print("PASS Rust/C H.264 VAAPI decode/encode, ASS, video timestamps and copied audio", metrics["pipeline"])

    # First fail a full GPU render after a successful hardware preflight. The
    # retry must see an empty private output, and must still encode on VAAPI.
    wrapper = root / "ffmpeg-retry"
    wrapper.write_text("""#!/bin/sh
gpu=0
hard=0
render=0
for arg do
    case "$arg" in
        -init_hw_device) gpu=1 ;;
        -hwaccel) hard=1 ;;
        -progress) render=1 ;;
    esac
done
if [ "$gpu" = 1 ] && [ "$render" = 1 ]; then
    if [ "$hard" = 1 ] || [ "$FAIL_GPU" = 1 ]; then
        printf 'partial data from failed GPU render' >> /proc/self/fd/5
        exit 1
    fi
fi
if [ "$render" = 1 ] && [ -s /proc/self/fd/5 ]; then
    printf 'private output not reset\\n' >&2
    exit 1
fi
exec ffmpeg "$@"
""")
    wrapper.chmod(0o700)
    retry_env = dict(gpu_env, VIDEOROLL_V2_FFMPEG=str(wrapper), VIDEOROLL_V2_RENDER_GPU_AUTO="YeS")
    retry = seed(root, env, h264)
    c_tick(retry_env, retry)
    result, out = receipt(retry, "dubbing")
    metrics = result["render_metrics"]
    assert metrics["encoder"] == "h264_vaapi" and metrics["decode_mode"] == "software-upload", metrics
    assert metrics["gpu_auto_enabled"] and metrics["gpu_requested"], metrics
    gpu_media(out, h264)
    failed = seed(root, env, h264)
    c_tick(dict(retry_env, FAIL_GPU="1"), failed)
    result, out = receipt(failed, "dubbing")
    metrics = result["render_metrics"]
    assert metrics["encoder"] == "libx264" and metrics["gpu_fallback_reason"], metrics
    gpu_media(out, h264)
    print("PASS automatic GPU selection, software upload retry, and clean CPU fallback")

    # The files and flock semantics below are the Rust admission protocol.
    # Hold two ASR windows, verify that C waits and can be paused, then release
    # one window and check that it can complete on the same physical device.
    waiting = seed(root, env, h264, explicit)
    task, workflow, _ = waiting["ids"]
    job = waiting["render"]
    base = root / ".hardware-admission-v1"
    identity = f"drm-{dev.stat().st_rdev}"
    queue = base / f"{identity}-render-queue"
    with (base / f"{identity}-asr.lock").open("a+") as a, (base / f"{identity}-asr.slot-1.lock").open("a+") as b:
        for lane in (a, b):
            fcntl.flock(lane, fcntl.LOCK_EX | fcntl.LOCK_NB)
            lane.seek(0)
            lane.truncate()
            lane.write("2400\n")
            lane.flush()
        stale = queue / "00000000000000000000-stale.ticket"
        stale.touch()
        with subprocess.Popen([str(f.C), "render-local-tick", task, workflow], env=gpu_env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
            try:
                wait_for(lambda: not stale.exists() and bool(list(queue.glob("*.ticket"))), process)
                assert sql(f"SELECT result#>>'{{render_progress,operation}}' FROM vr2_jobs WHERE id='{job}'") == (
                    "waiting_hardware_render")
                setting("workflow.global_pause", {"paused": True})
                stdout, stderr = process.communicate(timeout=15)
                assert process.returncode == 0 and stdout.strip() == "idle", (stdout, stderr)
                assert job_state(waiting) == ["pending", 0, None, None, None, None]
                assert not list(queue.glob("*.ticket")) and not list(root.rglob(".vr-new-*"))
            finally:
                setting("workflow.global_pause", {"paused": False})
                if process.poll() is None:
                    process.kill()
        fcntl.flock(b, fcntl.LOCK_UN)
        c_tick(gpu_env, waiting)
    receipt(waiting, "dubbing")
    print("PASS shared OpenVINO lanes, abandoned ticket cleanup, pause refund and VAAPI resume")


def ass_cache(root, env, device):
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 16, "video_preset": "veryfast"})
    setting("workflow.global_pause", {"paused": False})
    raw = root / "ass-cache.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=c=black:s=360x640:d=4:r=25",
                    "-f", "lavfi", "-i", "sine=frequency=440:duration=4", "-threads", "1", "-c:v", "libx264",
                    "-c:a", "aac", "-shortest", str(raw)], check=True, timeout=15)
    # Five states pass the structural planner, but on a short, narrow band
    # startup outweighs reuse. No blank or raster child should run at all.
    env = dict(env, INTEL_GPU_RENDER_DEVICE=device)
    short = seed(root, env, raw, {"render": {"use_intel_gpu": True}})
    c_tick(env, short)
    short_metrics = receipt(short, "dubbing")[0]["render_metrics"]
    assert short_metrics["subtitle_overlay_mode"] == "live-band", short_metrics

    # Keep the same cues and band, extending only the video so caching pays.
    raw = root / "ass-cache-long.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=c=black:s=360x640:d=128:r=25",
                    "-f", "lavfi", "-i", "sine=frequency=440:duration=128", "-threads", "2", "-c:v", "libx264",
                    "-preset", "ultrafast", "-c:a", "aac", "-shortest", str(raw)], check=True, timeout=30)
    # Force each fallback with a partial output. Verify that the next process
    # starts with an empty output and use real FFmpeg for successful attempts.
    wrapper = root / "ffmpeg-ass-cache"
    wrapper.write_text("""#!/bin/sh
  case "$FAIL_ASS:$*" in
    build:*clock.ffconcat*) exit 1 ;;
  esac
  if [ "$1" = '-progress' ]; then
    [ ! -s /proc/self/fd/5 ] || exit 98
    case "$FAIL_ASS:$*" in
      cache:*overlay.ffconcat*|overlay:*overlay_vaapi*)
        printf 'partial file from rejected overlay' > /proc/self/fd/5
        exit 1 ;;
    esac
  fi
  exec ffmpeg "$@"
""")
    wrapper.chmod(0o700)
    env = dict(env, INTEL_GPU_RENDER_DEVICE=device, VIDEOROLL_V2_FFMPEG=str(wrapper))
    outputs = {}
    cases = (("", "event-vfr"), ("cache", "live-band"), ("build", "live-band"),
             ("overlay", "legacy-full-frame-fallback"))
    for fail, mode in cases:
        x = seed(root, env, raw, {"render": {"use_intel_gpu": True}})
        c_tick(dict(env, FAIL_ASS=fail), x)
        result, out = receipt(x, "dubbing")
        metrics = result["render_metrics"]
        assert metrics["encoder"] == "h264_vaapi" and metrics["subtitle_overlay_mode"] == mode, metrics
        if mode != "legacy-full-frame-fallback":
            assert metrics["subtitle_overlay_height"] == 150, metrics
        if mode == "event-vfr":
            # The three blank states share one PNG, and there are two distinct cues.
            assert metrics["subtitle_event_cache_states"] == 5, metrics
            assert metrics["subtitle_event_cache_unique_textures"] == 3, metrics
            assert metrics["subtitle_event_cache_bytes"] > 0, metrics
        source, actual = media(raw), media(out)
        assert actual[0] == source[0] and actual[2] == source[2], (mode, actual[0], source[0])
        timing = lambda md5: [line.rsplit(",", 1)[0] for line in md5.splitlines() if not line.startswith("#")]
        assert timing(actual[1]) == timing(source[1])
        outputs[fail] = out

    # Compare every frame of the first four seconds (all cues and transitions). Count only
    # bright subtitle pixels to tolerate VAAPI composition and encoding roundoff.
    frame_size = 360 * 640
    def bright_boxes(path):
        data = subprocess.check_output(["ffmpeg", "-v", "error", "-i", str(path), "-map", "0:v:0",
            "-frames:v", "100", "-pix_fmt", "gray", "-threads", "1", "-f", "rawvideo", "-"], timeout=15)
        assert len(data) == 100 * frame_size
        boxes = []
        for start in range(0, len(data), frame_size):
            pixels = [p for p, v in enumerate(data[start:start + frame_size]) if v >= 220]
            xs = [p % 360 for p in pixels]
            ys = [p // 360 for p in pixels]
            boxes.append((min(xs), min(ys), max(xs), max(ys)) if pixels else None)
        return boxes

    reference = bright_boxes(outputs["overlay"])
    assert reference[0] is None and reference[-1] is None and any(reference)
    for fail in ("", "cache", "build"):
        for i, (expected, actual) in enumerate(zip(reference, bright_boxes(outputs[fail]))):
            assert bool(actual) == bool(expected), (fail, i, expected, actual)
            if expected:
                assert actual[1] >= 640 - 150 and max(abs(a - b) for a, b in zip(actual, expected)) <= 1, (
                    fail, i, expected, actual)
    print("PASS VAAPI production ASS cache deduplication, subtitle timing and positions, copied audio, live and legacy fallbacks")

    if os.environ.get("VIDEOROLL_C_TEST_NVENC") != "1":
        return
    for codec, profile, auto, node, encoder in (
        ("h264", {"use_nvenc": True}, False, device, "h264_nvenc"),
        ("hevc", {"use_nvenc": True}, False, device, "hevc_nvenc"),
        ("h264", {}, True, "/dev/dri/renderD999999", "h264_nvenc"),
        ("h264", {}, True, device, "h264_vaapi"),
        ("av1", {"use_nvenc": True, "use_intel_gpu": True}, False, device, "av1_vaapi"),
    ):
        x = seed(root, env, raw, {"render": {"video_codec": codec, **profile}})
        c_tick(dict(env, INTEL_GPU_RENDER_DEVICE=node, VIDEOROLL_V2_RENDER_GPU_AUTO=str(auto)), x)
        result, out = receipt(x, "dubbing")
        m = result["render_metrics"]
        print("GPU", encoder, m, flush=True)
        assert m["encoder"] == encoder and m["gpu_auto_enabled"] == auto, m
        nv = encoder.endswith("_nvenc")
        assert m["gpu_device"] == ("cuda:0" if nv else node), m
        assert m["decode_mode"] == ("cuda" if nv else "vaapi"), m
        assert m["pipeline"] == ("cuda-overlay" if nv else "vaapi-overlay"), m
        assert m["subtitle_overlay_mode"] == ("event-vfr-cuda" if nv else "event-vfr"), m
        assert m["subtitle_overlay_height"] == 150 and m["subtitle_event_cache_states"] == 5, m
        assert m["subtitle_event_cache_unique_textures"] == 3 and m["subtitle_event_cache_bytes"] > 0, m
        probe, frames, audio = media(out)
        assert probe["streams"][0]["codec_name"] == codec and audio == source[2]
        assert timing(frames) == timing(source[1]), (encoder, probe)
        for i, (expected, actual) in enumerate(zip(reference, bright_boxes(out))):
            assert bool(actual) == bool(expected), (encoder, i, expected, actual)
            if expected:
                assert max(abs(a - b) for a, b in zip(actual, expected)) <= 1, (encoder, i, expected, actual)
    print("PASS CUDA event cache, H.264/HEVC NVENC, Intel/CUDA selection and AV1 priority")


def run(root, db):
    env = f.env_for(root, db)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 20, "video_preset": "veryfast"})
    setting("workflow.global_pause", {"paused": False})
    raw = root / "sample.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=360x640:d=3",
                    "-f", "lavfi", "-i", "sine=frequency=440:duration=3", "-threads", "1", "-c:v", "mpeg4",
                    "-c:a", "aac", "-shortest", str(raw)], check=True, timeout=15)
    pair(root, env, raw, "bilingual hard subtitles", {}, True, "-layout-v2.mp4")
    pair(root, env, raw, "hard subtitles take precedence", {"render": {"burn_in": True, "soft_sub": True}},
         False, "-layout-v2.mp4")
    pair(root, env, raw, "soft subtitles", {"render": {"burn_in": False, "soft_sub": True}}, True, ".mkv")
    pair(root, env, raw, "original reuse", {"render": {"burn_in": False, "soft_sub": False}}, True, None)
    x = seed(root, env, raw, {"parallel_youdub": True})
    c_tick(env, x)
    receipt(x, "publish")
    print("PASS local parallel dubbing leaves primary workflow at publication")
    latest_registered(root, env, raw)
    recovery(root, env, raw)
    corrupt_cache(root, env, raw)
    device = os.environ.get("VIDEOROLL_C_TEST_VAAPI_DEVICE")
    if device:
        hardware(root, env, raw, device)
        ass_cache(root, env, device)
    else:
        print("SKIP hardware cases (set VIDEOROLL_C_TEST_VAAPI_DEVICE)")


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-render-local-") as work:
            if sys.argv[1:] == ["--ass-cache-only"]:
                ass_cache(Path(work), f.env_for(Path(work), f.initialize()), os.environ["VIDEOROLL_C_TEST_VAAPI_DEVICE"])
            else:
                run(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
