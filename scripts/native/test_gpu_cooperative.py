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

    def test_bridge_warm_only_and_legacy(self):
        lock=self.root/".videoroll-native-gpu.lock"
        with patch.dict(os.environ,{"VIDEOROLL_CUDA_ASR_ADAPTIVE":"1"}), patch.object(cuda_asr,"gpu_memory",return_value=(32768,20000)):
            with cuda_asr.gpu_admission(lock,True,False,priority=True) as mode:
                self.assertEqual(mode,"parallel")
            with cuda_asr.gpu_admission(lock,True,True,priority=True) as mode:
                self.assertEqual(mode,"burst")
            with cuda_asr.gpu_admission(lock,False,True,priority=True) as mode:
                self.assertEqual(mode,"exclusive")
        with patch.dict(os.environ,{"VIDEOROLL_V2_CUDA_ASR_ADAPTIVE":"0"}):
            with gpu.dubbing_unit(self.root) as mode:self.assertEqual(mode,"disabled")


if __name__=="__main__":unittest.main()
