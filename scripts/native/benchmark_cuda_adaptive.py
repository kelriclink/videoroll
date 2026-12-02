#!/usr/bin/env python3
"""Real V100 acceptance: original/gated Demucs A/B, then 600 s + TTS + Rust broker.
Must run as the service account, with production GPU and pipeline fenced.
Private test sockets, no database writes. Results omit transcript content.
"""
import argparse
import concurrent.futures as cf
from contextlib import contextmanager, ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import random
import signal
import socket
import statistics
import struct
import subprocess
import sys
import time

HERE=Path(__file__).resolve().parent
PY="/DATA/youdub-runtime/venv/bin/python"

def save(path,value):
    pending=path.with_suffix(".pending")
    pending.write_text(json.dumps(value,ensure_ascii=False,indent=2))
    pending.replace(path)

def await_file(path,timeout=900):
    deadline=time.monotonic()+timeout
    while not path.exists():
        if time.monotonic()>=deadline:raise TimeoutError(str(path))
        time.sleep(.05)

def read(path):return json.loads(path.read_text())

def child(kind,root):
    import torch
    import numpy as np
    import soundfile as sf
    from gpu_cooperative import torch_dubbing_unit,torch_stream_dubbing_unit
    torch.set_num_threads(4);torch.set_num_interop_threads(2)
    with torch_dubbing_unit(root):
        if kind=="demucs":
            source=Path(os.environ["VR_TEST_RUNTIME"])/"submodule/demucs"
            if os.getenv("VR_TEST_ENSEMBLE")=="1":
                source=HERE.parents[1]/"vendor/youdub_webui/submodule/demucs"
            sys.path.insert(0,str(source))
            from demucs.api import Separator
            model=Separator(model="htdemucs_ft",device="cuda",shifts=3,progress=False)
        else:
            sys.path.insert(0,os.environ["VR_TEST_RUNTIME"])
            import voxcpm_batch
            from backend.app.adapters import voxcpm
            net=voxcpm._load_model().tts_model
            cache=net.build_prompt_cache(reference_wav_path=os.environ["VR_TEST_REFERENCE"])
    if kind=="demucs":
        data,rate=sf.read(os.environ["VR_TEST_MIXTURE"],dtype="float32",always_2d=True)
        assert len(data)>=600*rate and data.shape[1]==2
        x=torch.from_numpy(np.ascontiguousarray(data[:600*rate].T))
        timings=[]
        ensemble=os.getenv("VR_TEST_ENSEMBLE")=="1"
        @contextmanager
        def gate():
            t=time.monotonic()
            with (torch_stream_dubbing_unit(root) if ensemble else torch_dubbing_unit(root)):
                begin=time.monotonic()
                try:yield
                finally:
                    if ensemble:torch.cuda.current_stream().synchronize()
                    else:torch.cuda.synchronize()
                    timings.append((time.monotonic()-begin,begin-t))
        def run(inp,gated,workers=1):
            random.seed(41);torch.manual_seed(41)
            timings.clear();torch.cuda.reset_peak_memory_stats()
            t=time.monotonic()
            with torch.inference_mode():
                kwargs={"compute_gate":gate if gated else None}
                if ensemble:kwargs["ensemble_workers"]=workers
                _,stems=model.separate_tensor(inp.clone(),rate,**kwargs)
            torch.cuda.synchronize()
            elapsed=time.monotonic()-t
            assert all(torch.isfinite(v).all() for v in stems.values())
            row={"audio_s":inp.shape[-1]/rate,"wall_s":elapsed,"ensemble_workers_requested":workers,"peak_alloc_mib":torch.cuda.max_memory_allocated()/2**20,
                 "units":len(timings),"max_unit_s":max((v[0] for v in timings),default=0),
                 "median_unit_s":statistics.median([v[0] for v in timings]) if timings else 0,
                 "gate_wait_s":sum(v[1] for v in timings)}
            return row,stems
        run(x[:,:rate*8],True)
        (root/"demucs.ready").touch()
        await_file(root/"ab.go")
        a,orig=run(x[:,:rate*60],False)
        b,gated=run(x[:,:rate*60],True,2 if ensemble else 1)
        compare={}
        for k,v in orig.items():
            y=gated[k]
            diff=(v-y).abs()
            compare[k]={"equal":bool(torch.equal(v,y)),"max_abs":float(diff.max()),"rms":float(diff.square().mean().sqrt())}
            assert torch.allclose(v,y,rtol=1e-4,atol=1e-5),compare
        del orig,gated
        save(root/"ab.json",{"original":a,"gated":b,"stems":compare})
        def hashes(stems):
            return {k:hashlib.sha256(memoryview(v.detach().cpu().contiguous().numpy()).cast("B")).hexdigest() for k,v in stems.items()}
        if ensemble:
            baseline,stems=run(x,True,1)
            baseline["hashes"]=hashes(stems)
            del stems
            save(root/"long_baseline.json",baseline)
        await_file(root/"long.go")
        (root/"demucs.started").touch()
        row,stems=run(x,True,2 if ensemble else 1)
        row["stems"]=list(stems)
        if ensemble:
            row["hashes"]=hashes(stems)
            assert row["hashes"]==baseline["hashes"],"600s output hashes differ"
            row["bitwise_equal"]=True
        save(root/"demucs.json",row)
        del stems
    else:
        texts=["你好，欢迎观看。","这个结果需要仔细检查。","我们将使用不同长度的文本与参考音频，对批量语音合成进行验证。",
               "如果希望提高视频配音吞吐量，就必须保证每条语音独立结束，并且让失败片段重新推理。",
               "在实际的长视频字幕工作流中，语音合成需要处理长度不一的句子。我们需要保持语音自然连贯，同时检查生成音频的长度、有效性与参考音频的匹配情况。"]
        items=[(texts[i%len(texts)],cache) for i in range(32)]
        def run():
            t=time.monotonic()
            with torch_dubbing_unit(root):
                admitted=time.monotonic()
                torch.manual_seed(41);np.random.seed(41);random.seed(41)
                torch.cuda.reset_peak_memory_stats()
                result=voxcpm_batch.synthesize(net,items)
                torch.cuda.synchronize()
                peak=torch.cuda.max_memory_allocated()/2**20
            assert len(result)==32 and all(e is None and voxcpm_batch.valid(w) for w,e in result)
            return {"wall_s":time.monotonic()-t,"gate_wait_s":admitted-t,"clips":len(result),
                    "audio_s":sum(len(w)/net.sample_rate for w,e in result),"peak_alloc_mib":peak}
        run()
        (root/"voxcpm.ready").touch()
        await_file(root/"tts.go" if os.getenv("VR_TEST_ENSEMBLE")=="1" else root/"long.go")
        (root/"voxcpm.started").touch()
        rows=[]
        for i in range(4):
            row=run();rows.append(row);save(root/f"tts-{i}.json",row)
        save(root/"voxcpm.json",rows)
    await_file(root/"exit",timeout=1200)

def gpu_status():
    rows=subprocess.check_output(["nvidia-smi","--query-gpu=memory.used,memory.total,memory.free,utilization.gpu","--format=csv,noheader,nounits"],text=True,timeout=5).splitlines()
    if len(rows)!=1:raise RuntimeError("one physical GPU required")
    return [int(v.strip()) for v in rows[0].split(",")]

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--child",choices=["demucs","voxcpm"])
    p.add_argument("--mixture",type=Path)
    p.add_argument("--audio",type=Path)
    p.add_argument("--reference",type=Path)
    p.add_argument("--runtime",type=Path,default=Path("/DATA/videoroll-rust-youdub"))
    p.add_argument("--release-idle-resident",action="store_true",help="release a verified sole idle YouDub resident under all production locks")
    p.add_argument("--ensemble",action="store_true",help="qualify the two-model production path on 600s input")
    a=p.parse_args()
    if a.child:return child(a.child,a.output)
    def terminate(signum,frame):raise SystemExit(128+signum)
    signal.signal(signal.SIGTERM,terminate)
    root=a.output.resolve()
    root.mkdir(parents=True,exist_ok=False)
    # Keep Unix socket paths below the platform length limit.
    storage=root/"s";storage.mkdir(mode=0o700)
    sockpath=storage/".asr-broker-v1/ipc.sock"
    assert len(os.fsencode(sockpath))<108
    runtime=a.runtime.resolve(strict=True)
    env=os.environ.copy()
    env.update(VR_TEST_ENSEMBLE="1" if a.ensemble else "0",VR_TEST_RUNTIME=str(runtime),VR_TEST_MIXTURE=str(a.mixture.resolve(strict=True)),
        VR_TEST_REFERENCE=str(a.reference.resolve(strict=True)),HF_HUB_OFFLINE="1",TRANSFORMERS_OFFLINE="1",
        OMP_NUM_THREADS="4",MKL_NUM_THREADS="4",OPENBLAS_NUM_THREADS="1",
        VIDEOROLL_V2_CUDA_ASR_OVERLAP="1",VIDEOROLL_V2_CUDA_ASR_ADAPTIVE="1",
        VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL="1",VIDEOROLL_V2_DUBBING_BACKEND="youdub",
        VIDEOROLL_V2_YOUDUB_RUNTIME=str(root),VIDEOROLL_YOUDUB_RUNTIME=str(root),
        VIDEOROLL_V2_STORAGE_ROOT=str(storage),SUBTITLE_WHISPER_MODEL_DIR="/DATA/videoroll/data/models/whisper",
        VIDEOROLL_V2_CUDA_ASR_BRIDGE=str(HERE/"cuda_asr.py"),
        VOXCPM_MODEL_DIR="/DATA/youdub-runtime/models/OpenBMB__VoxCPM2-modelscope-fp16",VOXCPM_OPTIMIZE="false")
    req={"op":"infer","timeout_ms":120000,"request":{"kind":"asr","engine":"cuda-whisper",
       "model_path":"/DATA/videoroll/data/models/whisper/large-v3","device":"cuda","device_index":0,"compute_type":"float16",
       "num_beams":1,"vad_enabled":True,"vad_threshold":.5,"language":"auto","audio":str(a.audio.resolve(strict=True))}}
    def rpc(request):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(130)
            s.connect(str(sockpath))
            b=json.dumps(request).encode();s.sendall(struct.pack(">I",len(b))+b)
            with s.makefile("rb") as f:
                h=f.read(4)
                if len(h)!=4:raise RuntimeError("broker closed")
                r=json.loads(f.read(struct.unpack(">I",h)[0]))
            assert r["ok"],r
            return r["result"]
    procs={};logs=[];peak=0;minfree=1<<30
    def observe():
        nonlocal peak,minfree
        used,total,free,util=gpu_status();peak=max(peak,used);minfree=min(minfree,free)
        if free<4096:raise RuntimeError("GPU free memory below 4096 MiB")
        for k,proc in procs.items():
            if proc.poll() is not None:raise RuntimeError(f"{k} exited {proc.returncode}")
    def wait(fn,phase,timeout=240):
        deadline=time.monotonic()+timeout;next_log=0
        while not fn():
            observe()
            if time.monotonic()>deadline:raise TimeoutError(phase)
            if time.monotonic()>=next_log:
                print("WAIT",phase,"peak_mib",peak,"min_free_mib",minfree,flush=True);next_log=time.monotonic()+15
            time.sleep(.25)
        observe()
    def spawn(k,args,stdin=None):
        log=(root/f"{k}.log").open("w");logs.append(log)
        procs[k]=subprocess.Popen(args,env=env,stdin=stdin,stdout=log,stderr=log)
    def asr():
        t=time.monotonic();r=rpc(req)
        assert r["segments"] and all(0<=s["start"]<s["end"]<=120.1 for s in r["segments"])
        return {"wall_s":time.monotonic()-t,"segments":len(r["segments"]),"mode":r["gpu_admission"],
            "sha256":hashlib.sha256(r["text"].encode()).hexdigest()}
    def start_wave(pool,n=4):return [pool.submit(asr) for _ in range(n)]
    with ExitStack() as stack:
        for name in (".videoroll-native-gpu.lock",".native-pipeline.lock"):
            fd=stack.enter_context((runtime/name).open("a"));fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
        launch=stack.enter_context((runtime/".videoroll-resident-start.lock").open("a"))
        fcntl.flock(launch,fcntl.LOCK_EX|fcntl.LOCK_NB)
        used,total,free,util=gpu_status()
        if used>1024 and a.release_idle_resident:
            import sqlite3
            assert util==0,"GPU executing"
            pid=int((runtime/"voxcpm-resident.pid").read_text().strip())
            pdir=Path("/proc")/str(pid)
            assert pdir.stat().st_uid==os.geteuid()
            argv=pdir.joinpath("cmdline").read_bytes().split(b"\0")
            assert len(argv)==4 and argv[2]==b"--serve" and Path(os.fsdecode(argv[1])).resolve()==Path("/opt/videoroll/current/scripts/native/youdub_bridge.py").resolve(),argv
            apps=subprocess.check_output(["nvidia-smi","--query-compute-apps=pid","--format=csv,noheader,nounits"],text=True).splitlines()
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
                used,total,free,util=gpu_status()
                if used<=1024 and util==0:break
                if time.monotonic()>deadline:raise RuntimeError("idle resident did not release GPU")
                time.sleep(.5)
            print("RELEASED_IDLE_RESIDENT",pid,flush=True)
        assert used<=1024 and util==0 and total>=30720,(used,total,free,util)
        pool=cf.ThreadPoolExecutor(4)
        try:
            spawn("broker",["/opt/videoroll/current/bin/videoroll-v2","asr-broker","--root",str(storage)],subprocess.PIPE)
            wait(lambda:sockpath.is_socket(),"broker",20)
            assert rpc({"op":"status"})["cuda_adaptive"]["enabled"]
            f=pool.submit(asr);wait(f.done,"asr warm",180);warm=f.result();print("ASR_WARM",json.dumps(warm),flush=True)
            for k in ("demucs","voxcpm"):
                spawn(k,[PY,str(Path(__file__).resolve()),"--child",k,"--output",str(root)])
                wait(lambda:(root/f"{k}.ready").exists(),"load "+k,240)
                print("READY",k,gpu_status(),flush=True)
            (root/"ab.go").touch()
            wait(lambda:(root/"ab.json").exists(),"60s A/B",180)
            ab=read(root/"ab.json")
            print("AB",json.dumps(ab),flush=True)
            if a.ensemble:
                wait(lambda:(root/"long_baseline.json").exists(),"600s serial baseline",420)
                print("BASELINE",json.dumps(read(root/"long_baseline.json")),flush=True)
            # Cold start after potentially >60 s idle must not be a priority lease.
            f=pool.submit(asr);wait(f.done,"asr rewarm",180);ref=f.result()
            assert ref["sha256"]==warm["sha256"]
            (root/"long.go").touch()
            t=time.monotonic()
            wait(lambda:(root/"demucs.started").exists() and (a.ensemble or (root/"voxcpm.started").exists()),"long start",10)
            # Real broker pressure, not caller-supplied priority flags.
            wave1=start_wave(pool)
            wait(lambda:all(f.done() for f in wave1),"concurrent ASR + TTS + Demucs",120)
            w1=[f.result() for f in wave1];print("WAVE1",json.dumps(w1),flush=True)
            if a.ensemble:
                (root/"tts.go").touch()
                wait(lambda:(root/"voxcpm.started").exists(),"TTS start",10)
            else:
                wait(lambda:(root/"voxcpm.json").exists(),"4 TTS batches",180)
                print("TTS",json.dumps(read(root/"voxcpm.json")),flush=True)
                wait(lambda:rpc({"op":"status"})["cuda_adaptive"]["cooldown_remaining_ms"]==0,"cooldown",30)
            assert not (root/"demucs.json").exists(),"long separation finished before second wave"
            wave2=start_wave(pool)
            wait(lambda:all(f.done() for f in wave2),"ASR + Demucs",120)
            w2=[f.result() for f in wave2];print("WAVE2",json.dumps(w2),flush=True)
            wait(lambda:(root/"voxcpm.json").exists(),"TTS completion",300)
            wait(lambda:(root/"demucs.json").exists(),"600s Demucs",650)
            dem=read(root/"demucs.json");tts=read(root/"voxcpm.json");status=rpc({"op":"status"})
            assert all(r["sha256"]==warm["sha256"] for r in w1+w2)
            assert sum(r["clips"] for r in tts)==128 and dem["audio_s"]==600
            assert status["cuda_adaptive"]["granted"]>=1 and status["cuda_adaptive"]["requested"]>=1,status
            assert minfree>=4096
            result={"ab":ab,"demucs":dem,"tts":tts,"asr_warm":warm,"wave1":w1,"wave2":w2,
                    "peak_mib":peak,"min_free_mib":minfree,"wall_s":time.monotonic()-t,
                    "broker":status["cuda_adaptive"]}
            if a.ensemble:
                result["long_baseline"]=read(root/"long_baseline.json")
                assert dem["bitwise_equal"]
                assert "ensemble=2" in (root/"demucs.log").read_text()
                assert "ensemble fallback" not in (root/"demucs.log").read_text()
            save(root/"acceptance.json",result)
            print("ACCEPTANCE",json.dumps(result),flush=True)
        finally:
            (root/"exit").touch()
            if "broker" in procs:procs["broker"].stdin.close()
            for proc in procs.values():
                try:proc.wait(timeout=5)
                except subprocess.TimeoutExpired:proc.kill();proc.wait()
            pool.shutdown(wait=True,cancel_futures=True)
            for log in logs:log.close()

if __name__=="__main__":main()
