"""Real PyTorch Demucs recursion tests using lightweight deterministic models.

CPU only: tests exact arithmetic and callback equivalence with/without
a compute gate, not quality or throughput of the pretrained GPU model.
"""
from contextlib import contextmanager
import random
import sys
from pathlib import Path
import unittest

import torch
from torch import nn

sys.path.insert(0,str(Path(__file__).resolve().parents[2]/"vendor/youdub_webui/submodule/demucs"))
from demucs.apply import BagOfModels,apply_model
from demucs.api import Separator


class TinySeparator(nn.Module):
    sources=["vocals","other"]
    samplerate=100
    audio_channels=2
    segment=.32

    def __init__(self, coefficient, observe=None):
        super().__init__()
        self.scale=nn.Parameter(torch.tensor(coefficient))
        self.observe=observe

    def forward(self,x):
        if self.observe:self.observe()
        y=x*self.scale
        return torch.stack((y,x-y),dim=1)


class ComputeGateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        torch.set_num_threads(2)

    def test_bag_shifts_overlap_preserve_exact_output_and_callbacks(self):
        state={"active":False,"entries":0,"forwards":0}
        @contextmanager
        def gate():
            self.assertFalse(state["active"],"nested compute gate")
            state["entries"]+=1
            state["active"]=True
            try:yield
            finally:state["active"]=False

        def forward():
            self.assertTrue(state["active"])
            state["forwards"]+=1

        def model(observe=None):
            return BagOfModels([TinySeparator(.35,observe),TinySeparator(.65,observe)],
                               weights=[[1,2],[3,1]])

        x=torch.linspace(-.75,.75,2*413).reshape(1,2,413)
        events=[[],[]]
        random.seed(42)
        before=apply_model(model(),x.clone(),shifts=3,overlap=.25,device="cpu",
                           callback=lambda d:events[0].append(dict(d)))
        random.seed(42)
        after=apply_model(model(forward),x.clone(),shifts=3,overlap=.25,device="cpu",
                          compute_gate=gate,callback=lambda d:events[1].append(dict(d)))
        self.assertTrue(torch.equal(before,after))
        self.assertEqual(events[0],events[1])
        self.assertGreater(state["forwards"],90)
        self.assertGreater(state["entries"],state["forwards"])
        self.assertFalse(state["active"])
        print("demucs exact tensor/callback match; leaf forwards",state["forwards"],
              "compute leases",state["entries"])

    def test_failure_releases_forward_gate(self):
        active=False
        @contextmanager
        def gate():
            nonlocal active
            self.assertFalse(active)
            active=True
            try:yield
            finally:active=False
        def fail():
            self.assertTrue(active)
            raise RuntimeError("injected forward failure")
        x=torch.ones(1,2,32)
        with self.assertRaisesRegex(RuntimeError,"injected forward failure"):
            apply_model(TinySeparator(.5,fail),x,shifts=0,split=True,device="cpu",compute_gate=gate)
        self.assertFalse(active)
        y=apply_model(TinySeparator(.5),x,shifts=0,split=True,device="cpu",compute_gate=gate)
        self.assertEqual(tuple(y.shape),(1,2,2,32))

    def test_separator_rejects_non_split_cooperative_request(self):
        obj=Separator.__new__(Separator)
        obj._split=False
        with self.assertRaisesRegex(ValueError,"requires split"):
            obj.separate_tensor(torch.zeros(2,32),100,compute_gate=lambda:None)


if __name__=="__main__":unittest.main()
