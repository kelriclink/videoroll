#!/usr/bin/env python3
"""Compare sequential htdemucs_ft vs bounded dual-model execution.
Do not run on an occupied GPU; no production model parameters are modified.
"""
import argparse,fcntl,json,os,random,signal,socket,sqlite3,statistics,subprocess,sys,time
from contextlib import ExitStack
from pathlib import Path

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--runtime",type=Path,default=Path("/DATA/videoroll-rust-youdub"))
    p.add_argument("--audio",type=Path,required=True)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--seconds",type=int,default=30,choices=[15,30,60,120])
    p.add_argument("--release-idle-resident",action="store_true",help="Release only a verified idle YouDub resident under all production fences")
    a=p.parse_args()
    with ExitStack() as stack:
        for name in (".videoroll-native-gpu.lock",".native-pipeline.lock",".videoroll-resident-start.lock"):
            f=stack.enter_context((a.runtime/name).open("a"))
            try:fcntl.flock(f,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except BlockingIOError:print("GPU_BUSY: production lock held");return 75
        def gpu_status():
            return tuple(map(int,subprocess.check_output(["nvidia-smi","--query-gpu=memory.used,memory.free,utilization.gpu","--format=csv,noheader,nounits"],text=True,timeout=5).strip().split(",")))
        used,free,util=gpu_status()
        if used>1024 and a.release_idle_resident:
            assert util==0,"GPU executing"
            runtime=a.runtime.resolve(strict=True)
            pid=int((runtime/"voxcpm-resident.pid").read_text().strip())
            pdir=Path("/proc")/str(pid)
            assert pdir.stat().st_uid==os.geteuid()
            argv=pdir.joinpath("cmdline").read_bytes().split(b"\0")
            assert len(argv)==4 and argv[2]==b"--serve" and Path(os.fsdecode(argv[1])).resolve()==Path("/opt/videoroll/current/scripts/native/youdub_bridge.py").resolve(),argv
            apps=subprocess.check_output(["nvidia-smi","--query-compute-apps=pid","--format=csv,noheader,nounits"],text=True,timeout=5).splitlines()
            assert [int(x.strip()) for x in apps]==[pid],apps
            with sqlite3.connect(f"file:{runtime}/data/youdub.sqlite?mode=ro",uri=True) as db:
                assert db.execute("select count(*) from tasks where status in ('running','queued')").fetchone()[0]==0
            with socket.socket(socket.AF_UNIX) as ping:
                ping.settimeout(2);ping.connect(str(runtime/"voxcpm-resident.sock"))
                ping.sendall(b'{"command":"ping"}\n')
                with ping.makefile("rb") as f:r=json.loads(f.readline())
                assert r["ok"] and r["result"]["pid"]==pid and r["result"]["gpu_loaded"],r
            fd=os.pidfd_open(pid)
            try:signal.pidfd_send_signal(fd,signal.SIGTERM)
            finally:os.close(fd)
            deadline=time.monotonic()+15
            while True:
                used,free,util=gpu_status()
                if used<=1024 and util==0:break
                if time.monotonic()>deadline:raise RuntimeError("idle resident did not release GPU")
                time.sleep(.5)
            print("RELEASED_IDLE_RESIDENT",pid,flush=True)
        if used>1024 or free<20000 or util!=0:
            print("GPU_BUSY: other processes/residents active; no benchmark started");return 75
        import torch,soundfile as sf,numpy as np
        from demucs_ensemble import parallel_ensemble
        sys.path.insert(0,str(Path(__file__).resolve().parents[2]/"vendor/youdub_webui/submodule/demucs"))
        from demucs.api import Separator
        from demucs.apply import apply_model
        torch.set_num_threads(4);torch.set_num_interop_threads(2)
        with sf.SoundFile(a.audio) as f:
            rate=f.samplerate;y=f.read(a.seconds*rate,always_2d=True,dtype="float32")
        assert len(y)==a.seconds*rate
        sep=Separator(model="htdemucs_ft",device="cuda",shifts=3,progress=False)
        assert rate==sep.samplerate and y.shape[1]==sep.audio_channels
        x=torch.from_numpy(np.ascontiguousarray(y.T));ref=x.mean(0)
        x=(x-ref.mean())/(ref.std()+1e-8);x=x[None]
        model=sep._model
        for m in model.models:
            t=getattr(m,"crosstransformer",None)
            print("MODEL",type(m).__name__,"segment",m.segment,"embedding",getattr(t,"emb",None),"position_shift",getattr(t,"sin_random_shift",None),flush=True)
        def run(mode):
            random.seed(41);torch.manual_seed(41);torch.cuda.reset_peak_memory_stats()
            start=time.monotonic()
            with torch.inference_mode():
                if mode=="original":out=apply_model(model,x,shifts=3,device="cuda",segment=sep._segment,overlap=sep._overlap)
                else:out=parallel_ensemble(model,x,shifts=3,device="cuda",workers=2,segment=sep._segment,overlap=sep._overlap)
            torch.cuda.synchronize()
            assert torch.isfinite(out).all()
            return out,{"mode":mode,"seconds":time.monotonic()-start,"allocated_peak_mib":torch.cuda.max_memory_allocated()/2**20}
        run("original");run("parallel")
        a.output.mkdir(parents=True,exist_ok=False)
        rows=[]
        for trial in range(2):
            out={}
            for mode in (("original","parallel") if trial==0 else ("parallel","original")):
                out[mode],r=run(mode);r["trial"]=trial;rows.append(r);print(json.dumps(r),flush=True)
            d=(out["original"]-out["parallel"]).abs()
            row={"trial":trial,"max_abs":float(d.max()),"rms":float(d.square().mean().sqrt()),"equal":bool(torch.equal(out["original"],out["parallel"])),"allclose":bool(torch.allclose(out["original"],out["parallel"],rtol=1e-4,atol=1e-5))}
            rows.append(row);print(json.dumps(row),flush=True)
            (a.output/"results.json").write_text(json.dumps(rows,indent=2))
            if not row["allclose"]:raise RuntimeError("parallel result outside tolerance")
        (a.output/"results.json").write_text(json.dumps(rows,indent=2))
        print("PASS real ensemble comparison")
        return 0
if __name__=="__main__":raise SystemExit(main())
