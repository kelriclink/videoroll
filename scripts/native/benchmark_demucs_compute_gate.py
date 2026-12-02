#!/usr/bin/env python3
"""Isolated real-model A/B: original Demucs vs internal cooperative leases.

Run with the YouDub Python environment and a local stereo audio input.
Uses the checked-out vendor code, not the currently deployed adapter.
Refuses to run while production owns the native GPU/pipeline fence.
"""
import argparse
from contextlib import ExitStack, contextmanager
import fcntl
import json
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys
import tempfile
import time


def gpu_status():
    rows=subprocess.check_output(
        ["nvidia-smi","--query-gpu=memory.used,memory.total,memory.free,utilization.gpu",
         "--format=csv,noheader,nounits"],text=True,timeout=5).splitlines()
    if len(rows)!=1:raise RuntimeError("single physical GPU required")
    return [int(v.strip()) for v in rows[0].split(",")]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--audio",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    parser.add_argument("--seconds",type=float,default=15)
    parser.add_argument("--start",type=float,default=0)
    parser.add_argument("--trials",type=int,default=2,choices=[1,2,3])
    parser.add_argument("--runtime",type=Path,default=Path("/DATA/videoroll-rust-youdub"))
    args=parser.parse_args()
    if not 0<args.seconds<=600 or args.start<0:parser.error("invalid audio interval")
    runtime=args.runtime.resolve(strict=True)
    with ExitStack() as stack:
        for name in (".videoroll-native-gpu.lock",".native-pipeline.lock"):
            fd=stack.enter_context((runtime/name).open("a"))
            try:fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except BlockingIOError:
                print("GPU_BUSY: production lock held; test not started",flush=True)
                return 75
        used,total,free,util=gpu_status()
        if used>1024 or util or free<16000:
            print("GPU_BUSY: accelerator not isolated; test not started",flush=True)
            return 75
        os.environ.update(HF_HUB_OFFLINE="1",TRANSFORMERS_OFFLINE="1")
        import numpy as np
        import soundfile as sf
        import torch
        import gpu_cooperative
        torch.set_num_threads(4)
        torch.set_num_interop_threads(2)
        source=Path(__file__).resolve().parents[2]/"vendor/youdub_webui/submodule/demucs"
        sys.path.insert(0,str(source))
        from demucs.api import Separator
        with sf.SoundFile(args.audio.resolve(strict=True)) as reader:
            reader.seek(round(args.start*reader.samplerate))
            data=reader.read(round(args.seconds*reader.samplerate),dtype="float32",always_2d=True)
            rate=reader.samplerate
        if len(data)<rate or data.shape[1]!=2:raise ValueError("stereo audio of at least one second required")
        x=torch.from_numpy(np.ascontiguousarray(data.T))
        model=Separator(model="htdemucs_ft",device="cuda",shifts=3,progress=False)
        # Warm up without mutating the comparison input.
        with torch.inference_mode():
            model.separate_tensor(x[:,:min(x.shape[1],rate*8)].clone(),rate)
        torch.cuda.synchronize()
        args.output.mkdir(parents=True,exist_ok=False)
        rows=[]
        with tempfile.TemporaryDirectory(prefix="vr-demucs-gates-") as gate_root:
            gate_root=Path(gate_root)
            for trial in range(args.trials):
                results={}
                order=("original","cooperative") if trial%2==0 else ("cooperative","original")
                for mode in order:
                    durations=[]
                    @contextmanager
                    def gate():
                        with gpu_cooperative.compute_unit(gate_root):
                            start=time.monotonic()
                            try:yield
                            finally:
                                torch.cuda.synchronize()
                                durations.append(time.monotonic()-start)
                    random.seed(41);torch.manual_seed(41)
                    torch.cuda.reset_peak_memory_stats()
                    start=time.monotonic()
                    with torch.inference_mode():
                        _,stems=model.separate_tensor(x.clone(),rate,
                           compute_gate=gate if mode=="cooperative" else None)
                    torch.cuda.synchronize()
                    elapsed=time.monotonic()-start
                    results[mode]={k:v.detach().cpu() for k,v in stems.items()}
                    if not all(torch.isfinite(v).all() for v in results[mode].values()):
                        raise RuntimeError("nonfinite output")
                    row={"trial":trial,"mode":mode,"audio_seconds":len(data)/rate,
                         "wall_seconds":elapsed,"peak_allocated_mib":torch.cuda.max_memory_allocated()/2**20,
                         "compute_units":len(durations),"max_unit_seconds":max(durations,default=0),
                         "median_unit_seconds":statistics.median(durations) if durations else 0}
                    rows.append(row)
                    print(json.dumps(row),flush=True)
                comparisons={}
                for name,a in results["original"].items():
                    b=results["cooperative"][name]
                    assert a.shape==b.shape
                    diff=(a-b).abs()
                    comparisons[name]={"equal":bool(torch.equal(a,b)),
                      "max_abs":float(diff.max()),"rms_error":float(diff.square().mean().sqrt())}
                    if not torch.allclose(a,b,rtol=1e-4,atol=1e-5):
                        raise RuntimeError(f"separation output changed: {name}: {comparisons[name]}")
                rows[-1]["comparison"]=comparisons
                (args.output/"results.json").write_text(json.dumps(rows,indent=2))
                print("COMPARISON",json.dumps(comparisons),flush=True)
                del results
        print("PASS isolated real model output comparison",flush=True)
        return 0


if __name__=="__main__":
    raise SystemExit(main())
