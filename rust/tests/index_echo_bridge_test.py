"""Offline tests of VideoRoll's adapter, using the real upstream video-dub
client and a local synthetic S2ST endpoint (no model/production writes).
Run with the Index-Echo client environment; set INDEX_ECHO_UPSTREAM to
the checked-out official video-dub directory for the integration test.
"""
import base64
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import numpy as np
import soundfile as sf

BRIDGE = Path(__file__).resolve().parents[2] / "scripts/native/index_echo_bridge.py"
spec = importlib.util.spec_from_file_location("index_echo_bridge", BRIDGE)
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)


def wav(seconds=0.7, sr=24000, silent=False):
    t = np.arange(round(sr * seconds), dtype=np.float32) / sr
    y = np.zeros_like(t) if silent else np.sin(t * 440 * 2 * np.pi) * 0.2
    b = io.BytesIO()
    sf.write(b, y, sr, format="WAV", subtype="PCM_16")
    return b.getvalue()


class IndexEchoBridgeTest(unittest.TestCase):
    def test_segment_validation(self):
        valid = {"ok": True, "text": "你好", "_wav_bytes": wav(), "hit_eos": True}
        self.assertEqual(bridge.checked_audio(valid), valid["_wav_bytes"])
        for changes in [
            {"ok": False}, {"text": ""}, {"_wav_bytes": None},
            {"_wav_bytes": wav(silent=True)}, {"_wav_bytes": wav(sr=16000)},
            {"_wav_bytes": b"not a wav"}, {"hit_eos": False},
        ]:
            with self.subTest(changes=list(changes)):
                with self.assertRaises((ValueError, RuntimeError)):
                    bridge.checked_audio(dict(valid, **changes))

    def test_quality_screens_omissions_repetition_and_short_speech(self):
        valid={"ok":True,"text":"我们正在观测地球天气变化","src_line":"We are observing changes in the weather on Earth","_wav_bytes":wav(seconds=2.0)}
        bridge.quality_check(valid,3.)
        self.assertEqual(valid["zh"],valid["src_line"])
        for change in [{"text":"啊"},{"src_line":"","zh":""},{"text":"我们正在我们正在我们正在我们正在"},{"_wav_bytes":wav(seconds=0.04)}]:
            with self.subTest(change=list(change)):
                with self.assertRaises(ValueError):
                    bridge.quality_check(dict(valid,**change),3.)

    def test_sentence_boundaries_keep_all_speech(self):
        with tempfile.TemporaryDirectory() as temp:
            ref=Path(temp)/"ref.srt"
            ref.write_text("1\n00:00:00,000 --> 00:00:02,000\n一句话没有结束，\n\n2\n00:00:02,100 --> 00:00:04,000\n现在结束。\n\n3\n00:00:04,200 --> 00:00:06,000\n下一句。\n")
            self.assertEqual(bridge.prefer_sentence_boundaries([(0.,2.),(2.1,4.),(4.2,6.)],ref,9.5),[(0.,4.),(4.2,6.)])

    def test_seed_changes_after_quality_failure(self):
        class Base:
            seeds=[]
            def dub(self,*a,**kw):
                Base.seeds.append(self.quality_seed)
                return {"ok":True,"text":"我们正在观测地球天气变化","zh":"We are observing changes in the weather on Earth","hit_eos":len(Base.seeds)>1,"_wav_bytes":wav(seconds=1.5)}
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            source=root/"input.wav"
            source.write_bytes(wav(seconds=3.0))
            client=bridge.checkpointed_client(Base,root/"cache","test",strict=True,job_attempt=2)()
            client.dub(source,"zh")
            client.dub(source,"zh")
            self.assertEqual(len(Base.seeds),2)
            self.assertNotEqual(Base.seeds[0],Base.seeds[1])

    def test_checkpoint_and_invalidation(self):
        class Base:
            calls = 0

            def dub(self, *args, **kwargs):
                Base.calls += 1
                return {"ok": True, "text": "你好", "_wav_bytes": wav()}

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source.wav"
            source.write_bytes(wav())
            cache = root / "cache"
            a = bridge.checkpointed_client(Base, cache, "model-a")()
            a.dub(source, "zh")
            a.dub(source, "zh")
            self.assertEqual(Base.calls, 1)
            next(cache.glob("*.wav")).write_bytes(b"corrupt")
            a.dub(source, "zh")
            self.assertEqual(Base.calls, 2)
            bridge.checkpointed_client(Base, cache, "model-b")().dub(source, "zh")
            self.assertEqual(Base.calls, 3)
            source.write_bytes(wav(seconds=0.9))
            a.dub(source, "zh")
            self.assertEqual(Base.calls, 4)

    def test_failure_cannot_enter_upstream_original_voice_fallback(self):
        class Base:
            def dub(self, *args, **kwargs):
                raise RuntimeError("fixture network failure")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source.wav"
            source.write_bytes(wav())
            client = bridge.checkpointed_client(Base, root / "cache", "fixture")()
            with self.assertRaises(ValueError):
                client.dub(source, "zh")
            self.assertEqual(list((root / "cache").glob("*.json")), [])

    def test_reuses_verified_stems_and_vad(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "input.wav"
            source.write_bytes(wav(seconds=2.0, sr=16000))
            counts = {"demucs": 0, "vad": 0}

            def separate(path, workdir, **kw):
                counts["demucs"] += 1
                v, i = root / "v.wav", root / "i.wav"
                v.write_bytes(wav(seconds=2.0, sr=16000))
                i.write_bytes(wav(seconds=2.0, sr=16000))
                return v, i

            def segment(path, **kw):
                counts["vad"] += 1
                return [(0.0, 1.0), (1.1, 2.0)]

            cached = bridge.cached_separation(separate, root / "stems")
            vad = bridge.cached_segmentation(segment, root / "vad")
            a, b = cached(source, root)
            self.assertEqual(cached(source, root), (a, b))
            self.assertEqual(vad(a), vad(a))
            self.assertEqual(counts, {"demucs": 1, "vad": 1})
            Path(a).write_bytes(b"damaged")
            cached(source, root)
            self.assertEqual(counts["demucs"], 2)
            next((root / "vad").glob("*.json")).write_text("[[3,4]]")
            vad(a)
            self.assertEqual(counts["vad"], 2)

    def test_token_limit_retries_only_failed_segment(self):
        class Base:
            calls = 0
            def dub(self, *args, **kwargs):
                Base.calls += 1
                return {"ok": True, "text": "你好", "_wav_bytes": wav(),
                        "hit_eos": Base.calls > 1}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source.wav"
            source.write_bytes(wav())
            client = bridge.checkpointed_client(Base, root / "cache", "fixture")()
            client.dub(source, "zh")
            client.dub(source, "zh")
            self.assertEqual(Base.calls, 2)

    @unittest.skipUnless(os.getenv("INDEX_ECHO_UPSTREAM"), "set INDEX_ECHO_UPSTREAM")
    def test_official_video_pipeline_and_resume(self):
        class Handler(BaseHTTPRequestHandler):
            calls = 0
            fail = False
            def log_message(self, *args):
                pass
            def send_json(self, data):
                body = json.dumps(data).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            def do_GET(self):
                self.send_json({"ok": True, "langs": ["zh"]})
            def do_POST(self):
                assert self.path == "/s2st"
                self.rfile.read(int(self.headers["Content-Length"]))
                Handler.calls += 1
                if Handler.fail:
                    self.send_json({"ok": True, "text": "你好"})
                    return
                self.send_json({"ok": True, "text": "你好", "zh": "hello",
                                "lang": "zh", "sr": 24000, "hit_eos": True,
                                "audio_b64": base64.b64encode(wav(seconds=1.0)).decode()})

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                source = root / "source.mp4"
                subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi",
                                "-i", "color=c=black:s=160x120:r=10:d=2",
                                "-f", "lavfi", "-i", "sine=frequency=330:duration=2",
                                "-shortest", "-c:v", "libx264", "-c:a", "aac", str(source)],
                               check=True, timeout=30)
                output = root / "dub.mp4"
                args = [sys.executable, str(BRIDGE), "--upstream", os.environ["INDEX_ECHO_UPSTREAM"],
                        "--checkpoint-dir", str(root / "cache"), "--revision", "fixture",
                        "--quality-v2", str(source), "--lang", "zh", "--s2st-url",
                        f"http://127.0.0.1:{server.server_port}", "--workers", "1",
                        "--no-separate", "--vad", "ffmpeg", "--srt", "--output", str(output)]
                # Mock deliberately skips real Demucs/VAD; actual client,
                # segmentation, HTTP, alignment, mux and manifest run.
                subprocess.run(args, check=True, timeout=60, capture_output=True)
                self.assertTrue(output.is_file())
                info=json.loads(subprocess.check_output(["ffprobe","-v","error","-select_streams","a:0","-show_entries","stream=sample_rate,channels","-of","json",str(output)]))
                self.assertEqual(info["streams"][0]["sample_rate"],"48000")
                self.assertEqual(info["streams"][0]["channels"],2)
                rows = json.loads(output.with_suffix(".segments.json").read_text())
                self.assertTrue(rows and all(row["text"] == "你好" for row in rows))
                first = Handler.calls
                self.assertGreater(first, 0)
                output.unlink()
                subprocess.run(args, check=True, timeout=60, capture_output=True)
                self.assertEqual(Handler.calls, first)
                self.assertTrue(output.is_file())
                Handler.fail = True
                args[args.index("fixture")] = "different-model"
                output.unlink()
                failed = subprocess.run(args, timeout=60, capture_output=True)
                self.assertNotEqual(failed.returncode, 0)
                self.assertFalse(output.exists())
                self.assertIn(b"VIDEOROLL_ECHO_ERROR segment_validation", failed.stderr)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)


if __name__ == "__main__":
    unittest.main()
