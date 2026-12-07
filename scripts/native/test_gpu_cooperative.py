"""Real process flock tests for ASR cooperative scheduling, no GPU required."""
import multiprocessing as mp
import os
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

import cuda_asr
import gpu_cooperative as gpu


def worker(root, priority, drain, ready, release):
    with gpu.compute_unit(root, priority=priority, drain_seconds=drain) as mode:
        ready.write_text(mode)
        deadline=time.monotonic()+15
        while not release.exists():
            if time.monotonic()>=deadline:raise RuntimeError("test worker not released")
            time.sleep(.025)


def wait_path(path,timeout):
    deadline=time.monotonic()+timeout
    while not path.exists():
        if time.monotonic()>=deadline:return False
        time.sleep(.025)
    return True

class GateTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory()
        self.root=Path(self.tmp.name)
        self.ctx=mp.get_context("spawn")
        self.children=[]

    def tearDown(self):
        for p,ready,release in self.children:
            release.touch()
            p.join(2)
            if p.is_alive():
                p.kill()
                p.join(2)
        self.tmp.cleanup()

    def spawn(self,priority=False,drain=.5):
        tag=str(len(self.children))
        ready=self.root/(tag+".ready")
        release=self.root/(tag+".release")
        p=self.ctx.Process(target=worker,args=(self.root,priority,drain,ready,release))
        p.start()
        item=(p,ready,release)
        self.children.append(item)
        return item

    def entered(self,item,mode):
        p,ready,release=item
        self.assertTrue(wait_path(ready,5))
        self.assertEqual(ready.read_text(),mode)

    def test_parallel_and_bounded_fallback(self):
        a=self.spawn();self.entered(a,"parallel")
        b=self.spawn();self.entered(b,"parallel")
        start=time.monotonic()
        c=self.spawn(True,.25);self.entered(c,"parallel_fallback")
        self.assertLess(time.monotonic()-start,3)
        self.assertTrue(a[0].is_alive())
        self.assertTrue(b[0].is_alive())

    def test_drain_blocks_new_unit_then_releases(self):
        a=self.spawn();self.entered(a,"parallel")
        b=self.spawn(True,3)
        # Wait for the actual priority intent lock rather than process timing.
        import fcntl
        deadline=time.monotonic()+3
        while True:
            with (self.root/".videoroll-gpu-intent-v1.lock").open("a") as f:
                try:fcntl.flock(f,fcntl.LOCK_SH|fcntl.LOCK_NB)
                except BlockingIOError:break
            self.assertLess(time.monotonic(),deadline)
            time.sleep(.025)
        c=self.spawn()
        self.assertFalse(wait_path(c[1],.1))
        a[2].touch()
        self.entered(b,"burst")
        self.assertFalse(wait_path(c[1],.15))
        b[2].touch()
        self.entered(c,"parallel")

    def test_death_releases_exclusive_gate(self):
        a=self.spawn(True);self.entered(a,"burst")
        b=self.spawn()
        self.assertFalse(wait_path(b[1],.1))
        a[0].kill();a[0].join(3)
        self.entered(b,"parallel")

    def test_bounded_admission_timeout_releases_intent(self):
        from threading import Event, Thread
        ready, release = Event(), Event()
        def hold():
            with gpu.exclusive_compute_unit(self.root):
                ready.set()
                release.wait(3)
        thread = Thread(target=hold)
        thread.start()
        try:
            self.assertTrue(ready.wait(1))
            start = time.monotonic()
            with gpu.bounded_admission_unit(self.root, warm=False, priority=False,
                                            deadline=start + .08) as mode:
                self.assertIsNone(mode)
            self.assertLess(time.monotonic() - start, .5)
        finally:
            release.set()
            thread.join(3)
        with gpu.bounded_admission_unit(self.root, warm=True, priority=True,
                                        deadline=time.monotonic()+1) as mode:
            self.assertEqual(mode, "burst")

    def test_demucs_admission_visible_before_python_worker_starts(self):
        import fcntl
        self.assertFalse(gpu.demucs_waiting(self.root))
        with (self.root / ".videoroll-demucs-admission-wait-v1.lock").open("a") as marker:
            fcntl.flock(marker, fcntl.LOCK_EX)
            self.assertTrue(gpu.demucs_waiting(self.root))
        self.assertFalse(gpu.demucs_waiting(self.root))

    def test_demucs_waiter_is_visible_until_memory_handoff(self):
        from threading import Event, Thread
        entered, release = Event(), Event()
        def separate():
            with gpu.demucs_memory(self.root):
                entered.set()
                release.wait(3)
        with gpu.moss_demucs_memory(self.root):
            thread = Thread(target=separate)
            thread.start()
            try:
                deadline = time.monotonic()+2
                while not gpu.demucs_waiting(self.root):
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.01)
                self.assertFalse(entered.is_set())
            except BaseException:
                release.set()
                raise
        try:
            self.assertTrue(entered.wait(2))
            self.assertFalse(gpu.demucs_waiting(self.root))
        finally:
            release.set()
            thread.join(3)

    def test_moss_waiter_blocks_new_demucs_until_memory_handoff(self):
        from threading import Event, Thread
        import fcntl
        current_entered, release_current = Event(), Event()
        moss_entered, release_moss = Event(), Event()
        next_entered, release_next = Event(), Event()

        def current_demucs():
            with gpu.demucs_memory(self.root):
                current_entered.set()
                release_current.wait(5)

        def moss_waiter():
            with gpu.moss_demucs_memory(self.root, priority=True):
                moss_entered.set()
                release_moss.wait(5)

        def next_demucs():
            with gpu.demucs_memory(self.root):
                next_entered.set()
                release_next.wait(5)

        first = Thread(target=current_demucs)
        first.start()
        self.assertTrue(current_entered.wait(1))
        priority = Thread(target=moss_waiter)
        priority.start()
        marker_path = self.root / ".videoroll-moss-demucs-memory-wait-v1.lock"
        deadline = time.monotonic() + 2
        while True:
            with marker_path.open("a") as marker:
                try:
                    fcntl.flock(marker, fcntl.LOCK_SH | fcntl.LOCK_NB)
                except BlockingIOError:
                    break
                else:
                    fcntl.flock(marker, fcntl.LOCK_UN)
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.01)
        later = Thread(target=next_demucs)
        later.start()
        try:
            self.assertFalse(next_entered.wait(.15))
            release_current.set()
            self.assertTrue(moss_entered.wait(2))
            self.assertFalse(next_entered.wait(.15))
            release_moss.set()
            self.assertTrue(next_entered.wait(2))
        finally:
            release_current.set()
            release_moss.set()
            release_next.set()
            first.join(3)
            priority.join(3)
            later.join(3)
        self.assertFalse(first.is_alive())
        self.assertFalse(priority.is_alive())
        self.assertFalse(later.is_alive())

    def test_asr_waiting_marker_precedes_next_moss_unit(self):
        from threading import Event, Thread
        import fcntl
        pending=Event()
        done=Event()
        order=[]
        def asr():
            pending.set()
            with gpu.bounded_admission_unit(self.root,warm=True,priority=True,
                                            deadline=time.monotonic()+3) as mode:
                self.assertIsNotNone(mode)
                order.append("asr")
        def moss():
            with gpu.exclusive_compute_unit(self.root):
                order.append("moss")
            done.set()
        with gpu.exclusive_compute_unit(self.root):
            a=Thread(target=asr);a.start()
            self.assertTrue(pending.wait(1))
            deadline=time.monotonic()+1
            while True:
                with (self.root/".videoroll-asr-admission-wait-v1.lock").open("a") as marker:
                    try:
                        fcntl.flock(marker,fcntl.LOCK_SH|fcntl.LOCK_NB)
                    except BlockingIOError:
                        break
                self.assertLess(time.monotonic(),deadline)
                time.sleep(.01)
            b=Thread(target=moss);b.start()
        a.join(4);b.join(4)
        self.assertTrue(done.is_set())
        self.assertEqual(order,["asr","moss"])

    def test_bridge_warm_only_and_legacy(self):
        lock=self.root/".videoroll-native-gpu.lock"
        with patch.dict(os.environ,{"VIDEOROLL_CUDA_ASR_ADAPTIVE":"1"}), patch.object(cuda_asr,"gpu_memory",return_value=(32768,20000)):
            with cuda_asr.gpu_admission(lock,True,False,priority=True) as mode:
                self.assertEqual(mode,"exclusive")
            with cuda_asr.gpu_admission(lock,True,True,priority=True) as mode:
                self.assertEqual(mode,"burst")
            with cuda_asr.gpu_admission(lock,False,True,priority=True) as mode:
                self.assertEqual(mode,"exclusive")
        with patch.dict(os.environ,{"VIDEOROLL_V2_CUDA_ASR_ADAPTIVE":"0"}):
            with gpu.dubbing_unit(self.root) as mode:self.assertEqual(mode,"disabled")


class BatchPolicyTests(unittest.TestCase):
    def setUp(self):
        cuda_asr._ADAPTIVE_BATCH_SIZE = 4
        cuda_asr._ADAPTIVE_SUCCESS_STREAK = 0

    def test_batch_size_is_capped_by_free_vram(self):
        request = {"batch_size": 8, "auto_batch": False}
        self.assertEqual(cuda_asr.choose_batch_size(request, 16000), 8)
        self.assertEqual(cuda_asr.choose_batch_size(request, 9000), 4)
        self.assertEqual(cuda_asr.choose_batch_size(request, 7000), 2)
        self.assertEqual(cuda_asr.choose_batch_size({"batch_size":1,"auto_batch":False},16000),1)

    def test_auto_batch_grows_after_three_successes(self):
        request = {"auto_batch": True}
        for _ in range(3):
            cuda_asr._record_batch_success(4, request, 8)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 8)
        self.assertEqual(cuda_asr._ADAPTIVE_SUCCESS_STREAK, 0)

    def test_auto_batch_does_not_grow_when_memory_cap_is_lower(self):
        request = {"auto_batch": True}
        for _ in range(4):
            cuda_asr._record_batch_success(2, request, 2)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 4)

    def test_oom_halves_adaptive_target(self):
        request = {"auto_batch": True}
        cuda_asr._ADAPTIVE_BATCH_SIZE = 8
        cuda_asr._record_batch_oom(8, request)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 4)
        cuda_asr._record_batch_oom(4, request)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 2)
        cuda_asr._record_batch_oom(2, request)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 1)

    def test_manual_batch_does_not_change_adaptive_target(self):
        request = {"auto_batch": False}
        cuda_asr._record_batch_success(4, request, 8)
        cuda_asr._record_batch_oom(4, request)
        self.assertEqual(cuda_asr._ADAPTIVE_BATCH_SIZE, 4)


class QualityPolicyTests(unittest.TestCase):
    def test_low_confidence_requires_correlated_signals_or_very_low_logprob(self):
        self.assertTrue(cuda_asr.is_low_confidence({"avg_logprob": -1.6, "no_speech_prob": 0.1, "compression_ratio": 1.1}))
        self.assertTrue(cuda_asr.is_low_confidence({"avg_logprob": -1.0, "no_speech_prob": 0.6, "compression_ratio": 1.1}))
        self.assertFalse(cuda_asr.is_low_confidence({"avg_logprob": -0.8, "no_speech_prob": 0.1, "compression_ratio": 1.1}))

    def test_retry_intervals_merge_overlaps_and_nearby_regions(self):
        self.assertEqual(cuda_asr.merge_intervals([(1, 2), (2.2, 3), (8, 9)]), [(1.0, 3.0), (8.0, 9.0)])

    def test_quality_score_prefers_better_logprob(self):
        better = [{"avg_logprob": -0.3, "no_speech_prob": 0.05, "compression_ratio": 1.2}]
        worse = [{"avg_logprob": -1.5, "no_speech_prob": 0.6, "compression_ratio": 3.0}]
        self.assertGreater(cuda_asr._quality_score(better), cuda_asr._quality_score(worse))

    def test_segment_serialization_keeps_word_timestamps(self):
        word = type("Word", (), {"word": "hello", "start": 0.2, "end": 0.5, "probability": 0.98})()
        segment = type("Segment", (), {
            "start": 0.1, "end": 0.7, "text": " hello ", "avg_logprob": -0.2,
            "no_speech_prob": 0.01, "compression_ratio": 1.1, "words": [word],
        })()
        row = cuda_asr._segment_dict(segment)
        self.assertEqual(row["text"], "hello")
        self.assertEqual(row["words"][0]["word"], "hello")
        self.assertAlmostEqual(row["words"][0]["start"], 0.2)

    def test_empty_runtime_status_is_safe(self):
        self.assertFalse(cuda_asr.runtime_status()["loaded"])


if __name__=="__main__":unittest.main()
