#!/usr/bin/env python3
"""Native C snapshot recovery and FFmpeg burn-in versus Rust's video_ass bytes."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

import source_recovery_differential as f
from native_subtitle_snapshot_differential import fixture, rewrite, hash_, exact, setting, sql
from subtitle_snapshot_tick import tick
from subtitle_ass_layout_oracle import extracted, layout
from render_overlay_band_oracle import extracted as band_source, request as band_request


def oracle(root):
    # Compile the original Rust cue validation, wrapping and style functions offline.
    (root / "src").mkdir()
    (root / "src/main.rs").write_text(extracted())
    (root / "src/bin").mkdir()
    (root / "src/bin/band.rs").write_text(band_source())
    (root / "Cargo.toml").write_text('''[package]
name="vr-ass-reference"
version="0.0.0"
edition="2021"
[dependencies]
serde={version="=1.0.229",features=["derive"]}
serde_json="=1.0.154"
icu_properties="=2.4.0"
''')
    target = root / "target"
    subprocess.run(["cargo", "build", "--offline", "--quiet", "--jobs", "3"], cwd=root,
                   env=dict(os.environ, CARGO_TARGET_DIR=str(target)), check=True, timeout=240)
    return target / "debug/vr-ass-reference"


def reference(binary, value):
    payload = json.dumps([json.dumps(value)])
    response = json.loads(subprocess.check_output([str(binary)], input=payload, text=True, timeout=10))[0]
    assert response["status"] == 200, response
    return response["body"].encode()


def prepare(env, entry, fail=False, band=False):
    flags = ["--overlay-band"] if band else []
    p = subprocess.run([str(f.C), "render-ass", *entry["ids"][:2], *flags], env=env,
                       capture_output=True, timeout=40)
    assert p.returncode == int(fail), (p.returncode, p.stderr)
    if fail:
        assert not p.stdout
    return p.stdout


def frame(video, script=None, band=None, height=None):
    filters = ["-vf", f"ass={script}"] if script else []
    if band:
        filters = ["-vf", f"crop=iw:{band}:0:ih-{band},ass={script},pad=iw:{height}:0:{height-band}"]
    return subprocess.check_output(["ffmpeg", "-v", "error", "-i", str(video), *filters,
        "-ss", "0.5", "-frames:v", "1", "-threads", "1", "-f", "rawvideo", "-pix_fmt", "gray", "-"], timeout=20)


def run(root, db, binary):
    env = f.env_for(root, db)
    setting("subtitle.auto_profile", {"primary_font_scale_percent": 105, "secondary_font_scale_percent": 85,
                                      "auto_dub_p2": False, "auto_publish": False})
    for w, h, export in [(360, 640, False), (640, 360, True)]:
        entry = fixture(root, export)
        task, workflow, job = entry["ids"]
        video = root / entry["raw"]
        video.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"color=s={w}x{h}:d=3",
                        "-threads", "1", "-c:v", "mpeg4", str(video)], check=True, timeout=20)
        size, sha = video.stat().st_size, hash_(video.read_bytes())
        sql(f"UPDATE assets SET sha256='{sha}',size_bytes={size} WHERE task_id='{task}' AND kind='video_raw'")
        meta = entry["meta"]
        meta["source_video_sha256"] = sha
        text = r"双语字幕自动换行测试中文全角标点。{\pos(4,8)} 한국어 🌍 مرحبا"
        meta["render_display"][0]["text"] = text
        meta["render_display"][0]["confidence"] = 1e-8
        rewrite(entry, entry["seg"], json.dumps(meta, ensure_ascii=False).encode())
        path = root / entry["key"]
        rewrite(entry, entry["key"], path.read_bytes().replace("中文".encode(), text.encode()))
        assert tick(env, entry) == "settled"
        for profile, primary, secondary in [({}, 105, 85),
                ({"subtitle": {"primary_font_scale_percent": 130}}, 130, 85),
                ({"subtitle": {"primary_font_scale_percent": 130},
                  "render": {"primary_font_scale_percent": 110, "secondary_font_scale_percent": 65}}, 110, 65)]:
            sql(f"UPDATE vr2_workflows SET configuration=configuration||'{json.dumps(profile)}'::jsonb WHERE id='{workflow}'")
            before = exact(entry)
            actual = prepare(env, entry)
            expected = reference(binary, layout(meta["render_display"], w, h, True, primary, secondary))
            assert actual == expected, (actual[-400:], expected[-400:])
            assert b"\\pos(" not in actual and b"\\rSecondary" in actual
            assert exact(entry) == before
        script = root / "layout.ass"
        script.write_bytes(actual)
        original, burned = frame(video), frame(video, script)
        assert len(original) == len(burned) == w*h and original != burned
        request = band_request(actual.decode(), w, h)
        ref = json.loads(subprocess.check_output([str(binary.with_name("band"))],
            input=json.dumps([json.dumps(request)]), text=True, timeout=10))[0]["body"]
        reduced = prepare(env, entry, band=True)
        assert reduced == (ref["script"].encode() if ref else actual)
        if ref:
            script.write_bytes(reduced)
            assert frame(video, script, ref["height"], h) == burned
            print("PASS pixel-identical overlay band", ref["height"], "of", h)
        else:
            assert w > h
            print("PASS full-frame fallback for oversized subtitle block")
        path.write_bytes(b"corrupt")
        prepare(env, entry, fail=True)
        print("PASS", w, h, "native receipt, font precedence, Rust byte parity, FFmpeg pixels and drift")


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-ass-render-") as tmp:
            root = Path(tmp)
            run(root, f.initialize(), oracle(root))
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
