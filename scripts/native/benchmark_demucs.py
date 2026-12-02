#!/usr/bin/env python3
"""Isolated SHIFTS benchmark. Uses two aligned reference stems as proxy truth.

Run only while the production GPU is idle. The same excerpt, model, seed,
sample rate and split settings are used for every configuration.
"""
from __future__ import annotations
import argparse
import fcntl
import json
import random
import statistics
import subprocess
import sys
import time
from pathlib import Path

import numpy as np
import soundfile as sf

def si_sdr(estimate, reference):
    x = np.asarray(estimate, dtype=np.float64).ravel()
    y = np.asarray(reference, dtype=np.float64).ravel()
    x -= x.mean()
    y -= y.mean()
    power = np.dot(y, y)
    if power <= 1e-10:
        raise ValueError("reference stem is silent")
    target = np.dot(x, y) / power * y
    return float(10*np.log10((np.dot(target,target)+1e-12)/(np.dot(x-target,x-target)+1e-12)))

def excerpt(path, start, seconds, rate, channels):
    with sf.SoundFile(path) as f:
        if f.samplerate != rate or f.channels != channels:
            raise ValueError(f"Expected {rate} Hz, {channels} channels: {path}")
        f.seek(round(start*rate))
        x = f.read(round(seconds*rate), dtype="float32", always_2d=True)
    if len(x) != round(seconds*rate):
        raise ValueError(f"Requested excerpt is outside {path}")
    return x

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--runtime", type=Path, required=True)
    p.add_argument("--vocals", type=Path, required=True)
    p.add_argument("--bgm", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--start", type=float, default=30)
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--trials", type=int, default=2)
    p.add_argument("--allow-idle-resident", action="store_true", help="permit only the verified idle VoxCPM resident, with exclusive production locks")
    args=p.parse_args()
    if args.start < 0 or not 5 <= args.seconds <= 120 or not 1 <= args.trials <= 5:
        p.error("require start>=0, 5<=seconds<=120, 1<=trials<=5")
    # Never bypass production GPU admission. Refuse rather than wait on a job.
    with (args.runtime/".videoroll-native-gpu.lock").open("a") as lock, (args.runtime/".native-pipeline.lock").open("a") as pipeline_lock:
        try:
            for gate in (lock, pipeline_lock):
                fcntl.flock(gate, fcntl.LOCK_EX|fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit("Production GPU or native pipeline is busy; benchmark not started.")
        gpu=subprocess.check_output(["nvidia-smi","--query-gpu=memory.used,memory.free,utilization.gpu","--format=csv,noheader,nounits"],text=True).splitlines()
        if len(gpu)!=1:
            raise SystemExit("Benchmark requires one NVIDIA GPU")
        used,free,util=map(int,gpu[0].split(","))
        if used>1024:
            if not args.allow_idle_resident or free<12000 or util!=0:
                raise SystemExit("GPU is not isolated; benchmark not started.")
            pid=int((args.runtime/"voxcpm-resident.pid").read_text())
            cmd=(Path("/proc")/str(pid)/"cmdline").read_bytes().split(b"\0")
            apps=subprocess.check_output(["nvidia-smi","--query-compute-apps=pid","--format=csv,noheader,nounits"],text=True).splitlines()
            if set(apps)!={str(pid)} or b"--serve" not in cmd or not any(b"youdub_bridge.py" in c for c in cmd):
                raise SystemExit("Unrecognized GPU resident; benchmark not started.")
            print(json.dumps({"idle_resident_pid":pid,"reserved_mib":used,"free_mib":free}),flush=True)
        sys.path.insert(0,str(args.runtime/"submodule/demucs"))
        import torch
        from demucs.api import Separator
        sep=Separator(model="htdemucs_ft",device="cuda",shifts=3,progress=False)
        rate,channels=sep.samplerate,sep.audio_channels
        v=excerpt(args.vocals,args.start,args.seconds,rate,channels)
        b=excerpt(args.bgm,args.start,args.seconds,rate,channels)
        mix=v+b
        scale=max(float(np.abs(mix).max()),1.)/0.9
        v/=scale;b/=scale;mix/=scale
        if min(float(np.mean(v*v)),float(np.mean(b*b))) < 1e-8:
            raise ValueError("Choose an excerpt with both audible stems")
        args.output.mkdir(parents=True,exist_ok=False)
        sf.write(args.output/"reference-vocals.wav",v,rate,subtype="FLOAT")
        sf.write(args.output/"reference-bgm.wav",b,rate,subtype="FLOAT")
        sf.write(args.output/"mixture.wav",mix,rate,subtype="FLOAT")
        tensor=torch.from_numpy(np.ascontiguousarray(mix.T))
        def run(shifts,seed,wav):
            random.seed(seed);np.random.seed(seed);torch.manual_seed(seed);torch.cuda.manual_seed_all(seed)
            sep.update_parameter(shifts=shifts)
            torch.cuda.synchronize();torch.cuda.reset_peak_memory_stats()
            start=time.perf_counter()
            with torch.inference_mode():
                _,stems=sep.separate_tensor(wav,rate)
            torch.cuda.synchronize()
            elapsed=time.perf_counter()-start
            vocals=stems["vocals"].detach().cpu().numpy().T
            bgm=sum(stem for key,stem in stems.items() if key!="vocals").detach().cpu().numpy().T
            if not (np.isfinite(vocals).all() and np.isfinite(bgm).all()):
                raise RuntimeError("Non-finite separated samples")
            return elapsed,vocals,bgm,torch.cuda.max_memory_allocated()/2**20
        run(1,20261202,tensor[:,:rate*5])
        rows=[]
        for trial in range(args.trials):
            for shifts in ((1,2,3) if trial%2==0 else (3,2,1)):
                dt,ve,be,peak=run(shifts,20261202+trial,tensor)
                row=dict(shifts=shifts,trial=trial,seconds=dt,rtf=dt/args.seconds,
                         vocals_si_sdr=si_sdr(ve,v),bgm_si_sdr=si_sdr(be,b),
                         peak_mib=peak)
                rows.append(row)
                print(json.dumps(row),flush=True)
                with (args.output/"results.jsonl").open("a") as f:f.write(json.dumps(row)+"\n")
                sf.write(args.output/f"s{shifts}-t{trial}-vocals.wav",ve,rate,subtype="FLOAT")
                sf.write(args.output/f"s{shifts}-t{trial}-bgm.wav",be,rate,subtype="FLOAT")
        for shifts in (1,2,3):
            group=[r for r in rows if r["shifts"]==shifts]
            print(json.dumps(dict(shifts=shifts,median_seconds=statistics.median(r["seconds"] for r in group),median_vocal_si_sdr=statistics.median(r["vocals_si_sdr"] for r in group),median_bgm_si_sdr=statistics.median(r["bgm_si_sdr"] for r in group))),flush=True)

if __name__=="__main__":
    main()
