"""No-GPU tests for experimental ASR admission and profile gating."""
import fcntl
import multiprocessing as mp
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch
import cuda_asr

def attempt_lock(path, mode, out):
    with open(path,"a") as file:
        try:
            fcntl.flock(file, mode | fcntl.LOCK_NB)
            out.put(True)
        except BlockingIOError:
            out.put(False)

class OverlapTests(unittest.TestCase):
    def probe(self,path,mode):
        ctx=mp.get_context("spawn")
        q=ctx.Queue()
        proc=ctx.Process(target=attempt_lock,args=(str(path),mode,q))
        proc.start()
        try:
            value=q.get(timeout=4)
            proc.join(4)
            self.assertEqual(proc.exitcode,0)
            return value
        finally:
            if proc.is_alive():proc.kill();proc.join()
            q.close()

    def test_shared_mode_excludes_legacy_and_second_asr(self):
        with tempfile.TemporaryDirectory() as tmp:
            lock=Path(tmp)/".videoroll-native-gpu.lock"
            # A simulated phased YouDub already holds the shared fence.
            with lock.open("a") as demucs, patch.object(cuda_asr,"gpu_memory",return_value=(32768,20000)):
                fcntl.flock(demucs,fcntl.LOCK_SH)
                with cuda_asr.gpu_admission(lock,True,False):
                    self.assertTrue(self.probe(lock,fcntl.LOCK_SH))
                    self.assertFalse(self.probe(lock,fcntl.LOCK_EX))
                    self.assertFalse(self.probe(lock.parent/".videoroll-cuda-asr-slot.lock",fcntl.LOCK_EX))
            self.assertTrue(self.probe(lock,fcntl.LOCK_EX))

    def test_small_gpu_rejected_and_legacy_unchanged(self):
        with tempfile.TemporaryDirectory() as tmp:
            lock=Path(tmp)/".videoroll-native-gpu.lock"
            with patch.object(cuda_asr,"gpu_memory",return_value=(24576,24000)):
                with self.assertRaisesRegex(RuntimeError,"budget"):
                    with cuda_asr.gpu_admission(lock,True,False):pass
                with cuda_asr.gpu_admission(lock,False,False):
                    self.assertFalse(self.probe(lock,fcntl.LOCK_SH))

    def test_profile(self):
        with patch.dict(os.environ,{"VIDEOROLL_CUDA_ASR_OVERLAP":"1"}):
            req={"compute_type":"float16","num_beams":1,"device_index":0}
            self.assertTrue(cuda_asr.overlap_profile(req,Path("large-v3"),120*16000))
            self.assertTrue(cuda_asr.overlap_profile({**req,"encoder_retry_enabled":True},Path("large-v3"),120*16000))
            self.assertFalse(cuda_asr.overlap_profile({**req,"num_beams":5},Path("large-v3"),120*16000))
            self.assertFalse(cuda_asr.overlap_profile(req,Path("large-v3"),121*16000))
            self.assertFalse(cuda_asr.overlap_profile(req,Path("other"),120*16000))
        with patch.dict(os.environ,{"VIDEOROLL_CUDA_ASR_OVERLAP":"0"}):
            self.assertFalse(cuda_asr.overlap_profile(req,Path("large-v3"),120*16000))

if __name__=="__main__":unittest.main()
