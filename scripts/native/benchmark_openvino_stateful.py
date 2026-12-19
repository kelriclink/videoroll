#!/usr/bin/env python3
"""Isolated experiments: one compiled encoder/two requests; real stateful
decoder KV-cache batch parity on fixed synthetic hidden states and tokens.
Not a complete ASR decoder or a production inference implementation.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

def memory(path):
    raw = path.read_text()
    m = re.search(r"(?ms)^local0:.*?^\s*usage:\s*(\d+)", raw)
    if not m:
        raise RuntimeError("i915 local memory unavailable")
    return int(m.group(1))

def experiment(a):
    import numpy as np
    import openvino as ov
    core=ov.Core()
    props={"PERFORMANCE_HINT":"LATENCY","NUM_STREAMS":"1"}
    rng=np.random.default_rng(20261210)
    if a.mode=="encoder":
        model=core.read_model(a.model/"openvino_encoder_model.xml")
        model.reshape({0:[1,128,3000]})
        compiled=core.compile_model(model,a.device,props)
        del model
        x=rng.normal(0,.5,(2,1,128,3000)).astype(np.float32)
        r1,r2=compiled.create_infer_request(),compiled.create_infer_request()
        baseline=[r1.infer({0:v})[0].copy() for v in x]
        elapsed=[]
        for _ in range(3):
            t=time.monotonic()
            r1.start_async({0:x[0]})
            r2.start_async({0:x[1]})
            r1.wait();r2.wait()
            elapsed.append(time.monotonic()-t)
        result=[r.get_output_tensor(0).data.copy() for r in (r1,r2)]
        delta=max(float(np.max(np.abs(v-w))) for v,w in zip(baseline,result))
        assert all(np.isfinite(v).all() for v in result)
        print(json.dumps({"mode":"encoder_shared","compiled_models":1,"requests":2,
            "pair_median_ms":sorted(elapsed)[1]*1000,"max_abs_diff":delta}),flush=True)
        return
    # Fixed teacher-forced tokens avoid conflating decoder state correctness
    # with token selection, timestamp rules, or early EOS handling.
    n=a.batch
    hidden=rng.normal(0,.1,(4,1500,1280)).astype(np.float32)
    model=core.read_model(a.model/"openvino_decoder_model.xml")
    compiled=core.compile_model(model,a.device,props)
    del model
    req=compiled.create_infer_request()
    beam=np.arange(n,dtype=np.int32)
    prompt=np.array([[50258,50259,50360]],dtype=np.int64)
    steps=[]
    outputs=[]
    initial=time.monotonic()
    for step in range(9):
        ids=np.tile(prompt,(n,1)) if step==0 else np.full((n,1),1000+step,dtype=np.int64)
        t=time.monotonic()
        req.infer({"input_ids":ids,"encoder_hidden_states":hidden[:n],"beam_idx":beam})
        elapsed=time.monotonic()-t
        logits=req.get_output_tensor(0).data[:,-1,:].copy()
        assert np.isfinite(logits).all(), "nonfinite logits"
        outputs.append(logits)
        if step:steps.append(elapsed)
        else:prefill=elapsed
    values=np.stack(outputs,axis=1)
    if n==1:
        # Reuse one compiled decoder; reset all KV state between samples.
        ref=[values[0]]
        for i in range(1,4):
            for state in req.query_state():state.reset()
            row=[]
            for step in range(9):
                ids=prompt if step==0 else np.full((1,1),1000+step,dtype=np.int64)
                req.infer({"input_ids":ids,"encoder_hidden_states":hidden[i:i+1],"beam_idx":beam})
                row.append(req.get_output_tensor(0).data[0,-1,:].copy())
            ref.append(np.stack(row))
        np.save(a.reference,np.stack(ref))
    baseline=np.load(a.reference)[:n]
    diff=values-baseline
    agree=float(np.mean(np.argmax(values,axis=-1)==np.argmax(baseline,axis=-1)))
    print(json.dumps({"mode":"decoder_kv","batch":n,"steps":len(steps),
        "state_count":len(req.query_state()),"prefill_s":prefill,
        "step_median_ms":sorted(steps)[len(steps)//2]*1000,
        "tokens_per_second":n*len(steps)/sum(steps),
        "max_abs_diff":float(np.max(np.abs(diff))),
        "rmse":float(np.sqrt(np.mean(diff**2))),"argmax_agreement":agree}),flush=True)

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--model",type=Path,required=True)
    p.add_argument("--device",default="GPU.0")
    p.add_argument("--memory-stat",type=Path,required=True)
    p.add_argument("--limit-gib",type=float,default=5.5)
    p.add_argument("--mode",choices=["all","encoder","decoder"],default="all")
    p.add_argument("--batch",type=int,default=1)
    p.add_argument("--reference",type=Path)
    a=p.parse_args()
    if a.mode!="all":
        experiment(a)
        return
    if memory(a.memory_stat)>1024**3:raise SystemExit("GPU is not idle")
    with tempfile.TemporaryDirectory(prefix="vr-stateful-") as tmp:
        ref=Path(tmp)/"ref.npy"
        for mode,batch in [("encoder",1),("decoder",1),("decoder",2),("decoder",4)]:
            args=[sys.executable,__file__,"--model",str(a.model),"--device",a.device,
                "--memory-stat",str(a.memory_stat),"--mode",mode,"--batch",str(batch),
                "--reference",str(ref)]
            with tempfile.TemporaryFile(mode="w+") as out,tempfile.TemporaryFile(mode="w+") as err:
                child=subprocess.Popen(args,stdout=out,stderr=err)
                start=time.monotonic();peak=0;failure=None
                try:
                    while child.poll() is None:
                        peak=max(peak,memory(a.memory_stat))
                        if peak>a.limit_gib*1024**3:failure="memory limit";break
                        if time.monotonic()-start>150:failure="timeout";break
                        time.sleep(.1)
                finally:
                    if child.poll() is None:child.kill()
                    child.wait()
                out.seek(0);err.seek(0)
                if failure or child.returncode:
                    print(json.dumps({"mode":mode,"batch":batch,"error":failure or err.read()[-1800:],
                         "peak_local_gib":peak/1024**3}),flush=True)
                    if mode=="decoder" and batch==1:break
                else:
                    v=json.loads(out.read().splitlines()[-1]);v["peak_local_gib"]=peak/1024**3
                    print(json.dumps(v),flush=True)
                time.sleep(1)
if __name__=="__main__":main()
