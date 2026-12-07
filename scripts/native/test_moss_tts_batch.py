#!/usr/bin/env python3
"""CPU-only contract tests for the MOSS TTS adapter helpers and recovery path."""
from __future__ import annotations

import importlib.util
import json
import os
import sqlite3
from unittest.mock import patch
from pathlib import Path
from types import SimpleNamespace
import tempfile
import threading
import time
import unittest

import numpy as np
import torch

MODULE = Path(__file__).with_name("moss_tts_batch.py")
SPEC = importlib.util.spec_from_file_location("moss_tts_batch_tested", MODULE)
MOSS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOSS)


class MossBatchTests(unittest.TestCase):
    def test_default_and_configured_batch_options(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(MOSS.options(root), (True, 16))
            (root / "videoroll-control.json").write_text(json.dumps({
                "moss_auto_batch": True,
                "moss_batch_size": 16,
            }))
            self.assertEqual(MOSS.options(root), (True, 16))
            (root / "videoroll-control.json").write_text(json.dumps({
                "moss_auto_batch": False,
                "moss_batch_size": 32,
            }))
            self.assertEqual(MOSS.options(root), (False, 1))

    def test_batch_size_is_bounded_and_invalid_values_fall_back(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for value, expected in [(0, 1), (100, 32), ("16", 16), (True, 16)]:
                (root / "videoroll-control.json").write_text(json.dumps({
                    "moss_auto_batch": True,
                    "moss_batch_size": value,
                }))
                self.assertEqual(MOSS.options(root), (True, expected))

    def test_idle_release_timeout_contract(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertFalse(MOSS.idle_release_due(root, 0, 59))
            self.assertTrue(MOSS.idle_release_due(root, 0, 60))
            for value, expected in [(15, 15), (600, 600), (0, 60), (601, 60), (True, 60), ("15", 60)]:
                (root / "videoroll-control.json").write_text(json.dumps({"moss_idle_seconds": value}))
                self.assertEqual(MOSS.idle_seconds(root), expected)
                self.assertFalse(MOSS.idle_release_due(root, 10, 10 + expected - 1))
                self.assertTrue(MOSS.idle_release_due(root, 10, 10 + expected))

    @patch.object(MOSS, "_host_memory_pressure", return_value=False)
    def test_idle_release_keeps_only_cpu_caches(self, _pressure):
        MOSS.release_moss()
        try:
            processor = object()
            MOSS._PROCESSOR = processor
            MOSS._MODEL = object()
            MOSS._cache_reference("idle-test", torch.ones((2, 32), dtype=torch.int32))
            self.assertTrue(MOSS.release_moss(keep_cpu_cache=True))
            self.assertFalse(MOSS.is_loaded())
            self.assertIs(MOSS._PROCESSOR, processor)
            self.assertEqual(MOSS._REFERENCE_CACHE["idle-test"].device.type, "cpu")
            MOSS.release_moss()
            self.assertIsNone(MOSS._PROCESSOR)
            self.assertFalse(MOSS._REFERENCE_CACHE)
        finally:
            MOSS.release_moss()

    def test_expected_audio_token_frames_from_milliseconds(self):
        self.assertEqual(
            MOSS.expected_frames({"start_time": 0, "end_time": 6180}),
            77,
        )
        self.assertEqual(
            MOSS.expected_frames({"start_time": 2000, "end_time": 0}),
            32,
        )
        self.assertEqual(
            MOSS.expected_frames({"dst": "中文测试"}),
            32,
        )

    def test_duration_buckets_keep_original_indices(self):
        rows = [
            {"index": 3, "expected_frames": 60, "text_tokens": 20},
            {"index": 2, "expected_frames": 40, "text_tokens": 10},
            {"index": 1, "expected_frames": 80, "text_tokens": 30},
            {"index": 4, "expected_frames": 40, "text_tokens": 8},
        ]
        buckets = MOSS.groups(rows, 2)
        self.assertEqual([[row["index"] for row in b] for b in buckets],
                         [[4, 2], [3, 1]])

    def test_reference_cache_is_cpu_bounded_and_reusable(self):
        MOSS._REFERENCE_CACHE.clear()
        MOSS._REFERENCE_CACHE_BYTES = 0
        codes = torch.ones((66, 32), dtype=torch.int32)
        MOSS._cache_reference("ref-a", codes)
        self.assertIn("ref-a", MOSS._REFERENCE_CACHE)
        self.assertEqual(MOSS._REFERENCE_CACHE["ref-a"].device.type, "cpu")
        self.assertEqual(
            MOSS._REFERENCE_CACHE_BYTES,
            codes.numel() * codes.element_size(),
        )
        MOSS._cache_reference("ref-a", codes * 2)
        self.assertEqual(len(MOSS._REFERENCE_CACHE), 1)
        self.assertEqual(int(MOSS._REFERENCE_CACHE["ref-a"][0, 0]), 2)

    def test_retry_single_uses_three_distinct_seed_attempts(self):
        attempts = []
        saved = []
        old_processor = MOSS._PROCESSOR
        try:
            MOSS._PROCESSOR = SimpleNamespace(
                model_config=SimpleNamespace(sampling_rate=24000)
            )

            def attempt(rows, *, attempt=0):
                attempts.append(attempt)
                if attempt < 2:
                    return "error", "synthetic retryable generation error"
                return "ok", [(0, torch.tensor([[1, 2]], dtype=torch.long))]

            def decode(packed):
                return [np.ones(240, dtype=np.float32)]

            def save(path, waveform, sample_rate):
                saved.append((path.name, sample_rate, len(waveform)))

            row = {"index": 7, "expected_frames": 64, "text_tokens": 12}
            progress = {
                "path": lambda index: Path(f"{index:04d}.wav"),
                "total": 1,
                "completed": 0,
                "callback": None,
            }
            with patch.object(MOSS, "_attempt_generate", side_effect=attempt), \
                 patch.object(MOSS, "_decode_batch", side_effect=decode), \
                 patch.object(MOSS, "_save_audio", side_effect=save), \
                 patch.object(torch.cuda, "empty_cache"):
                MOSS._retry_single(row, progress)
            self.assertEqual(attempts, [0, 1, 2])
            self.assertEqual(len({MOSS._generation_seed([row], n) for n in attempts}), 3)
            self.assertEqual(progress["completed"], 1)
            self.assertEqual(saved, [("0007.wav", 24000, 240)])
        finally:
            MOSS._PROCESSOR = old_processor

    def test_oom_batch_recursively_splits_and_commits_each_clip(self):
        saved = []
        old_attempt = MOSS._attempt_generate
        old_decode = MOSS._decode_batch
        old_save = MOSS._save_audio
        old_processor = MOSS._PROCESSOR
        try:
            MOSS._PROCESSOR = SimpleNamespace(
                model_config=SimpleNamespace(sampling_rate=24000)
            )

            def attempt(rows):
                if len(rows) > 1:
                    return "oom", "synthetic OOM"
                return "ok", [(0, torch.tensor([[1, 2]], dtype=torch.long))]

            def decode(packed):
                return [np.ones(240, dtype=np.float32) for _ in packed]

            def save(path, waveform, sample_rate):
                saved.append((path.name, sample_rate, len(waveform)))

            MOSS._attempt_generate = attempt
            MOSS._decode_batch = decode
            MOSS._save_audio = save
            rows = [
                {"index": i, "expected_frames": 64, "text_tokens": 12}
                for i in range(1, 5)
            ]
            progress = {
                "path": lambda index: Path(f"{index:04d}.wav"),
                "total": 4,
                "completed": 0,
                "callback": None,
            }
            MOSS._process_chunk(rows, progress)
            self.assertEqual(progress["completed"], 4)
            self.assertEqual(sorted(name for name, _, _ in saved),
                             ["0001.wav", "0002.wav", "0003.wav", "0004.wav"])
            self.assertTrue(all(sr == 24000 and n == 240 for _, sr, n in saved))
        finally:
            MOSS._attempt_generate = old_attempt
            MOSS._decode_batch = old_decode
            MOSS._save_audio = old_save
            MOSS._PROCESSOR = old_processor

    def test_reference_buckets_bound_padding_and_preserve_hashes(self):
        import soundfile as sf
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for i, duration in enumerate([9, 1, 2, 1, 8, 3]):
                path = Path(directory) / f"{i}.wav"
                sf.write(path, np.zeros(duration*8000, dtype=np.float32), 8000)
                paths.append((str(i), path))
            groups = list(MOSS._reference_groups(paths, max_batch=3))
            self.assertEqual(sorted(d for g in groups for d,_ in g), list("012345"))
            for group in groups:
                durations = [sf.info(str(p)).duration for _,p in group]
                self.assertLessEqual(len(group), 3)
                self.assertLessEqual(max(durations)*len(group), 48)
                self.assertLessEqual(max(durations), max(1.,min(durations))*2)

    def test_reference_oom_splits_only_failed_group(self):
        attempts=[]
        processor = SimpleNamespace()
        def encode(paths):
            attempts.append((MOSS._CODEC_DEVICE,len(paths)))
            if MOSS._CODEC_DEVICE=="cuda" and len(paths)>1:
                raise torch.cuda.OutOfMemoryError("synthetic")
            return [torch.ones((3,32),dtype=torch.long) for _ in paths]
        processor.encode_audios_from_path=encode
        def move(device):
            MOSS._CODEC_DEVICE=device
        old_device=MOSS._CODEC_DEVICE
        try:
            with patch.object(MOSS,"_move_codec",side_effect=move):
                rows=MOSS._encode_reference_group(processor,[(str(i),Path(str(i))) for i in range(4)],"cuda")
            self.assertEqual([d for d,_,_ in rows],list("0123"))
            self.assertEqual([n for _,n in attempts],[4,2,1,1,2,1,1])
            self.assertTrue(all(d=="cuda" for _,_,d in rows))
        finally:
            MOSS._CODEC_DEVICE=old_device

    def test_reference_single_oom_defers_cpu_work(self):
        calls=[]
        def encode(paths):
            calls.append(MOSS._CODEC_DEVICE)
            if MOSS._CODEC_DEVICE=="cuda":
                raise torch.cuda.OutOfMemoryError("synthetic singleton")
            return [torch.ones((3,32),dtype=torch.long)]
        old=MOSS._CODEC_DEVICE
        def move(device):
            MOSS._CODEC_DEVICE=device
        try:
            with patch.object(MOSS,"_move_codec",side_effect=move):
                processor=SimpleNamespace(encode_audios_from_path=encode)
                group=[("ref",Path("ref.wav"))]
                result=MOSS._encode_reference_group(processor,group,"cuda",defer_cpu=True)
                self.assertEqual(result,[("ref",None,"cpu_pending")])
                self.assertEqual(calls,["cuda"])
                MOSS._encode_reference_group(processor,group,"cpu")
                self.assertEqual(calls,["cuda","cpu"])
        finally:
            MOSS._CODEC_DEVICE=old

    def test_disk_reference_cache_restart_isolation_and_corruption(self):
        from moss_reference_cache import ReferenceStore
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)/"cache"
            tokens=torch.arange(64).reshape(2,32).long()
            a=ReferenceStore(root,"revision-a")
            a.put_many([("audio",tokens)])
            b=ReferenceStore(root,"revision-a")
            self.assertTrue(torch.equal(b.get("audio"),tokens))
            self.assertIsNone(ReferenceStore(root,"revision-b").get("audio"))
            with sqlite3.connect(b.path) as db:
                db.execute("UPDATE tokens SET blob=x'00'")
            self.assertIsNone(b.get("audio"))
            self.assertEqual(root.stat().st_mode & 0o777,0o700)

    def test_reference_codes_content_dedup_and_disk_restart(self):
        from contextlib import nullcontext
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            a, b = root/"a.wav", root/"b.wav"
            a.write_bytes(b"identical audio fixture")
            b.write_bytes(a.read_bytes())
            tokens = torch.arange(64).reshape(2,32).long()
            encoded = []
            def encode(processor, group, device, **kwargs):
                encoded.extend(group)
                return [(digest, tokens, device) for digest, _ in group]
            with patch.object(MOSS, "_ensure_processor", return_value=object()), \
                 patch.object(MOSS, "_reference_groups", side_effect=lambda missing, **kw: [missing] if missing else []), \
                 patch.object(MOSS, "_batch_compute", side_effect=lambda *a: nullcontext()), \
                 patch.object(MOSS, "_encode_reference_group", side_effect=encode), \
                 patch.object(MOSS, "_move_codec"), \
                 patch.object(torch.cuda, "is_available", return_value=True), \
                 patch.object(torch.cuda, "mem_get_info", return_value=(16*2**30,32*2**30)), \
                 patch("moss_reference_cache.model_identity", return_value="fixture-identity"), \
                 patch.object(MOSS, "_REFERENCE_CACHE", MOSS._REFERENCE_CACHE.__class__()), \
                 patch.object(MOSS, "_REFERENCE_CACHE_BYTES", 0):
                first = MOSS._reference_codes([a,b,a], runtime=root)
                self.assertEqual(len(first),1)
                self.assertEqual(len(encoded),1)
                MOSS._REFERENCE_CACHE.clear()
                MOSS._REFERENCE_CACHE_BYTES = 0
                second = MOSS._reference_codes([b], runtime=root)
                self.assertEqual(len(encoded),1)
                self.assertTrue(torch.equal(second[MOSS._sha256(b)],tokens))

    def test_pressure_releases_cpu_codec_cache(self):
        MOSS.release_moss()
        try:
            MOSS._MODEL=object()
            MOSS._PROCESSOR=object()
            MOSS._cache_reference("pressure",torch.ones((2,32),dtype=torch.long))
            with patch.object(MOSS,"_host_memory_pressure",return_value=True):
                self.assertTrue(MOSS.release_moss(keep_cpu_cache=True))
            self.assertIsNone(MOSS._PROCESSOR)
            self.assertEqual(len(MOSS._REFERENCE_CACHE),0)
        finally:
            MOSS.release_moss()

    def test_decode_window_separates_generation_and_resident_codec_phase(self):
        from contextlib import contextmanager
        events = []
        saved = []
        @contextmanager
        def gate(runtime, phase):
            events.append(("enter", phase))
            yield
            events.append(("exit", phase))
        def generate(rows):
            events.append(("generate", rows[0]["index"]))
            return "ok", [(0, None)] * len(rows)
        def decode(packed, *, keep_codec=False):
            events.append(("decode", keep_codec))
            return [np.ones(240, dtype=np.float32)] * len(packed)
        chunks = [[{"index": 1}], [{"index": 2}]]
        progress = {"path": lambda i: Path(f"{i}.wav"), "total": 2,
                    "completed": 0, "callback": None}
        processor = SimpleNamespace(model_config=SimpleNamespace(sampling_rate=24000))
        with patch.dict(os.environ, {"MOSS_CODEC_RESIDENCY": "window"}), \
             patch.object(MOSS, "_batch_compute", gate), \
             patch.object(MOSS, "_attempt_generate", generate), \
             patch.object(MOSS, "_decode_batch", decode), \
             patch.object(MOSS, "_move_codec", side_effect=lambda device: events.append(("move", device))), \
             patch.object(MOSS, "_save_audio", side_effect=lambda path, *a: (saved.append(path.name), events.append(("save", path.name)))), \
             patch.object(MOSS, "_PROCESSOR", processor):
            MOSS._process_window(Path("."), chunks, progress)
        self.assertEqual(saved, ["1.wav", "2.wav"])
        self.assertEqual(progress["completed"], 2)
        self.assertEqual(events, [
            ("enter", "generation_unit"), ("generate", 1), ("exit", "generation_unit"),
            ("enter", "generation_unit"), ("generate", 2), ("exit", "generation_unit"),
            ("enter", "decode_window"), ("decode", True), ("decode", True),
            ("move", "cpu"), ("exit", "decode_window"),
            ("save", "1.wav"), ("save", "2.wav"),
        ])

    def test_asr_lane_signals_memory_wait_before_compute_admission(self):
        import fcntl
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertFalse(MOSS._asr_waiting(root))
            with (root / ".videoroll-cuda-asr-slot.lock").open("a") as lane:
                fcntl.flock(lane, fcntl.LOCK_EX)
                self.assertTrue(MOSS._asr_waiting(root))
            self.assertFalse(MOSS._asr_waiting(root))

    def test_adaptive_codec_boundary_keeps_or_evicts_by_headroom(self):
        for mode, free_mib, waiting, evict in [
            ("window", 16000, False, True),
            ("adaptive", 8192, False, False),
            ("adaptive", 8192, True, True),
            ("adaptive", 12000, True, False),
            ("adaptive", 2000, False, True),
        ]:
            with self.subTest(mode=mode, free=free_mib, waiting=waiting), \
                 patch.dict(os.environ, {"MOSS_CODEC_RESIDENCY": mode}), \
                 patch.object(MOSS, "_CODEC_DEVICE", "cuda"), \
                 patch.object(MOSS, "_asr_waiting", return_value=waiting), \
                 patch.object(torch.cuda, "synchronize"), \
                 patch.object(torch.cuda, "empty_cache"), \
                 patch.object(torch.cuda, "mem_get_info", return_value=(free_mib*2**20, 32*2**30)), \
                 patch.object(MOSS, "_move_codec") as move:
                MOSS._codec_boundary(Path("."))
                self.assertEqual(move.call_count, int(evict))
                if evict:
                    move.assert_called_once_with("cpu")

    def test_decode_window_bound(self):
        for value, expected in [("0", 1), ("4", 4), ("99", 8), ("bad", 4)]:
            with patch.dict(os.environ, {"MOSS_DECODE_WINDOW_BATCHES": value}):
                self.assertEqual(MOSS._decode_window_size(), expected)

    def test_exclusive_gpu_gate_drains_shared_compute(self):
        gpu_path = Path(__file__).with_name("gpu_cooperative.py")
        gpu_spec = importlib.util.spec_from_file_location("gpu_cooperative_tested", gpu_path)
        gpu = importlib.util.module_from_spec(gpu_spec)
        gpu_spec.loader.exec_module(gpu)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shared_entered = threading.Event()
            release_shared = threading.Event()
            exclusive_entered = threading.Event()

            def shared_job():
                with gpu.compute_unit(root):
                    shared_entered.set()
                    release_shared.wait(2)

            def exclusive_job():
                with gpu.exclusive_compute_unit(root):
                    exclusive_entered.set()

            shared = threading.Thread(target=shared_job)
            exclusive = threading.Thread(target=exclusive_job)
            shared.start()
            self.assertTrue(shared_entered.wait(1))
            exclusive.start()
            time.sleep(0.1)
            self.assertFalse(exclusive_entered.is_set())
            release_shared.set()
            self.assertTrue(exclusive_entered.wait(1))
            shared.join(1)
            exclusive.join(1)

    def test_demucs_allocation_waits_for_idle_moss_release(self):
        from gpu_cooperative import moss_demucs_memory
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            entered = threading.Event()
            MOSS.acquire_memory_lease(root)
            MOSS._MODEL = object()
            def demucs():
                with moss_demucs_memory(root):
                    entered.set()
            thread = threading.Thread(target=demucs)
            thread.start()
            try:
                self.assertFalse(entered.wait(0.15))
                self.assertTrue(MOSS.release_moss(keep_cpu_cache=True))
                self.assertTrue(entered.wait(2))
            finally:
                MOSS.release_moss()
                thread.join(2)
            self.assertFalse(thread.is_alive())

    def test_helper_upgrade_preserves_unfinished_tasks(self):
        import youdub_bridge as bridge
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "source"
            runtime = Path(directory) / "runtime"
            for root in (source, runtime):
                for rel in ("backend", "submodule/demucs/demucs", "submodule/demucs/conf"):
                    path = root / rel
                    path.mkdir(parents=True)
                    (path / "file.py").write_text("x=1\n")
                (root / "LICENSE").write_text("license")
            (runtime / "data").mkdir()
            with sqlite3.connect(runtime / "data/youdub.sqlite") as db:
                db.execute("CREATE TABLE tasks(status TEXT)")
                db.execute("INSERT INTO tasks VALUES ('running')")
            marker = runtime / ".source_sha256"
            marker.write_text("old\n")
            with patch.object(bridge, "SOURCE", source), patch.object(bridge, "RUNTIME", runtime):
                with patch.object(bridge, "upstream_version", return_value="new"):
                    self.assertTrue(bridge.prepare()["helper_only"])
                    self.assertEqual(marker.read_text(), "new\n")
                (source / "backend/file.py").write_text("x=2\n")
                with patch.object(bridge, "upstream_version", return_value="changed"):
                    with self.assertRaisesRegex(RuntimeError, "active tasks"):
                        bridge.prepare()
                self.assertEqual(marker.read_text(), "new\n")
                self.assertEqual((runtime / "backend/file.py").read_text(), "x=1\n")

    def test_fp16_cache_conversion_and_invalidation(self):
        from moss_fp16_cache import build, validated_cache
        from safetensors.torch import save_file, load_file
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, target = root / 'source', root / 'cache'
            source.mkdir()
            shard = 'model-00001-of-00001.safetensors'
            values = torch.tensor([0.0, 1.25, -2.5, 0.001], dtype=torch.bfloat16)
            save_file({'weight': values}, str(source / shard), metadata={'format':'pt'})
            (source / 'model.safetensors.index.json').write_text(json.dumps({'weight_map': {'weight': shard}}))
            (source / 'config.json').write_text('{}')
            with patch.dict(os.environ, {'MOSS_TTS_FP16_CACHE':'1'}):
                build(source, target)
                self.assertEqual(validated_cache(source, target), target)
                self.assertTrue(torch.equal(load_file(str(target / shard))['weight'], values.half()))
                with patch.dict(os.environ, {'MOSS_TTS_FP16_CACHE':'0'}):
                    self.assertIsNone(validated_cache(source, target))
                (source / 'config.json').write_text('{"changed":true}')
                self.assertIsNone(validated_cache(source, target))

    def test_original_audio_only_job_does_not_load_moss(self):
        self.assertTrue(callable(MOSS.release_moss))
        self.assertFalse(MOSS.is_loaded())


if __name__ == "__main__":
    unittest.main(verbosity=2)
