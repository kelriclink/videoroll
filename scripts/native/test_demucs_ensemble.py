import random
import sys
from pathlib import Path
import unittest
import torch
from torch import nn
sys.path.insert(0,str(Path(__file__).resolve().parents[2]/"vendor/youdub_webui/submodule/demucs"))
from demucs.apply import BagOfModels,apply_model
from demucs_ensemble import parallel_ensemble

class Tiny(nn.Module):
    sources=["vocals","other"];samplerate=100;audio_channels=2;segment=.32
    def __init__(self,factor):
        super().__init__();self.weight=nn.Parameter(torch.tensor(factor))
    def forward(self,x):
        y=x*self.weight
        return torch.stack((y,x-y),dim=1)

class EnsembleTests(unittest.TestCase):
    def test_preserves_shift_sequence_and_weighted_output(self):
        torch.set_num_threads(2)
        x=torch.linspace(-.75,.75,826).reshape(1,2,413)
        def model():
            return BagOfModels([Tiny(.2),Tiny(.35),Tiny(.65),Tiny(.8)],weights=[[1,2],[3,1],[2,1],[1,3]])
        random.seed(41)
        ref=apply_model(model(),x,shifts=3,device="cpu")
        for workers in (1,2):
            got=parallel_ensemble(model(),x,shifts=3,device="cpu",seed=41,workers=workers)
            self.assertTrue(torch.equal(ref,got))
    def test_interleaved_zero_position_shift_draws(self):
        from types import SimpleNamespace
        class PositionalTiny(Tiny):
            def __init__(self,factor):
                super().__init__(factor)
                self.crosstransformer=SimpleNamespace(emb="sin",sin_random_shift=0)
            def forward(self,x):
                assert random.randrange(1)==0
                # Position-dependent output makes changed shift offsets visible.
                return super().forward(x*torch.linspace(.3,1.,x.shape[-1]))
        def model():
            return BagOfModels([PositionalTiny(.3),PositionalTiny(.7)])
        x=torch.linspace(-.75,.75,826).reshape(1,2,413)
        random.seed(41)
        ref=apply_model(model(),x,shifts=3,device="cpu")
        got=parallel_ensemble(model(),x,shifts=3,device="cpu",seed=41,workers=2)
        self.assertTrue(torch.equal(ref,got))
    def test_rejects_invalid_offsets(self):
        with self.assertRaisesRegex(ValueError,"invalid explicit"):
            apply_model(Tiny(.5),torch.ones(1,2,32),shifts=3,shift_offsets=[99],device="cpu")

if __name__=="__main__":unittest.main()
