"""CPU-only fault-injection regression tests; also runnable without pytest."""
from __future__ import annotations

import sqlite3
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import patch

import numpy as np
import soundfile as sf

from backend.app import database, pipeline
from backend.app.adapters import demucs


class FakeTensor:
    def __init__(self, array):
        self.array = array

    def __add__(self, other):
        return FakeTensor(self.array + other.array)

    def detach(self):
        return self

    def cpu(self):
        return self

    def numpy(self):
        return self.array


class RecoveryTests(unittest.TestCase):
    def test_sqlite_wal_and_locked_progress(self):
        with tempfile.TemporaryDirectory() as directory:
            with patch.object(database, "DB_PATH", Path(directory) / "test.sqlite"):
                database.init_db()
                task_id = database.create_task("https://www.youtube.com/watch?v=abcdefghijk")
                writer = database.connect()
                try:
                    self.assertEqual(writer.execute("PRAGMA journal_mode").fetchone()[0], "wal")
                    writer.execute("BEGIN IMMEDIATE")
                    writer.execute("UPDATE tasks SET title='uncommitted' WHERE id=?", (task_id,))
                    # Readers remain available while a write transaction is held.
                    self.assertIsNotNone(database.get_task(task_id))
                    runner = pipeline.PipelineRunner(task_id)
                    runner.stage_progress("separate", 25, "busy progress")
                    self.assertNotIn("separate", runner._progress_state)
                    writer.rollback()
                    runner.stage_progress("separate", 30, "available progress")
                    self.assertEqual(runner._progress_state["separate"][0], 30)
                    database.update_stage(task_id, "separate", status="succeeded")
                    task = database.get_task(task_id)
                    self.assertEqual(next(s for s in task["stages"] if s["name"]=="separate")["status"], "succeeded")
                    # A real schema error must never be silently ignored.
                    with patch.object(database, "update_stage", side_effect=sqlite3.OperationalError("no such table")):
                        with self.assertRaises(sqlite3.OperationalError):
                            runner.stage_progress("tts", 50, "bad schema")
                finally:
                    writer.close()

    def test_demucs_pcm_identity_ignores_container_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory)/"first.wav"
            second = Path(directory)/"second.wav"
            samples = np.arange(100, dtype=np.float32)/200
            sf.write(first, samples, 100, subtype="FLOAT")
            raw = bytearray(first.read_bytes())
            # libsndfile FLOAT WAV files contain a PEAK timestamp. If the
            # container differs while the decoded samples match, reuse is safe.
            pos = raw.find(b"PEAK")
            if pos >= 0:
                raw[pos+12:pos+16] = b"\x01\x02\x03\x04"
            else:
                raw.extend(b"JUNK\x04\x00\x00\x00test")
                raw[4:8] = (len(raw)-8).to_bytes(4, "little")
            second.write_bytes(raw)
            self.assertNotEqual(demucs._sha256(first), demucs._sha256(second))
            self.assertEqual(demucs._pcm_sha256(first), demucs._pcm_sha256(second))
            sf.write(second, samples+0.1, 100, subtype="FLOAT")
            self.assertNotEqual(demucs._pcm_sha256(first), demucs._pcm_sha256(second))

    def test_demucs_resume_and_corruption(self):
        rate, channels = 100, 2
        samples = np.stack((np.sin(np.arange(1000)/17), np.cos(np.arange(1000)/13)), axis=1).astype(np.float32)*0.5
        calls = []
        control = {"fail_at": 3}

        class FakeSeparator:
            def __init__(self, **kwargs):
                self.samplerate = rate
                self.audio_channels = channels

            def separate_tensor(self, wav, sample_rate):
                calls.append(wav.array.shape[1])
                if len(calls) == control["fail_at"]:
                    raise RuntimeError("injected interruption")
                return wav, {"vocals": FakeTensor(wav.array*0.5), "other": FakeTensor(wav.array*0.3)}

        torch = types.ModuleType("torch")
        torch.from_numpy = FakeTensor
        api = types.ModuleType("demucs.api")
        api.Separator = FakeSeparator
        package = types.ModuleType("demucs")
        package.api = api

        def extract(video_file, destination, sr, ch):
            destination.parent.mkdir(parents=True, exist_ok=True)
            sf.write(destination, samples, rate, subtype="FLOAT")
            return destination

        with tempfile.TemporaryDirectory() as directory, patch.dict(sys.modules, {"torch":torch,"demucs":package,"demucs.api":api}), patch.object(demucs, "_demucs_source_path", return_value=Path("/fake/demucs")), patch.object(demucs, "_device", return_value="cpu"), patch.object(demucs, "_extract_audio", side_effect=extract), patch.object(demucs, "OVERLAP_SECONDS", 1), patch.dict("os.environ", {"DEMUCS_CHUNK_SECONDS":"2","DEMUCS_SHIFTS":"3"}):
            root = Path(directory)
            session = root/"resume"
            with self.assertRaisesRegex(RuntimeError, "injected interruption"):
                demucs.separate_audio(root/"source.mp4", session)
            receipt_dir = session/".demucs-resume-v1"
            self.assertEqual(len(list(receipt_dir.glob("*.json"))),2)
            self.assertEqual(len(calls),3)
            control["fail_at"] = -1
            result = demucs.separate_audio(root/"source.mp4", session)
            self.assertEqual(len(calls),6) # 2 retained chunks, 3 newly inferred.
            self.assertFalse(receipt_dir.exists())
            calls.clear()
            clean = demucs.separate_audio(root/"source.mp4",root/"clean")
            self.assertEqual(len(calls),5)
            for a,b in zip(result,clean):
                self.assertEqual(a.read_bytes(), b.read_bytes())
            # A corrupted checkpoint must invalidate the dependent suffix.
            calls.clear()
            control["fail_at"] = 4
            broken = root/"corruption"
            with self.assertRaisesRegex(RuntimeError, "injected interruption"):
                demucs.separate_audio(root/"source.mp4",broken)
            (broken/".demucs-resume-v1"/"000001.vocals.rf64").write_bytes(b"corrupt")
            calls.clear()
            control["fail_at"] = -1
            result = demucs.separate_audio(root/"source.mp4",broken)
            self.assertEqual(len(calls),4)
            for a,b in zip(result,clean):
                self.assertEqual(a.read_bytes(), b.read_bytes())


if __name__ == "__main__":
    unittest.main()
