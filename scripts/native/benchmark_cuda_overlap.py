#!/usr/bin/env python3
"""Real three-backend V100 overlap experiment; only runs with production GPU fenced.
The same warm model instances and inputs are used for serial and parallel runs.
"""
import argparse, fcntl, json, os, random, signal, subprocess, sys, time
from pathlib import Path

def child(kind, root):
    import numpy as np
    if kind == "asr":
        sys.path.insert(0,str(Path(__file__).resolve().parent))
        import cuda_asr
        req=dict(kind="asr",engine="cuda-whisper",model_path=os.environ["VR_BENCH_ASR_MODEL"],
                 audio=os.environ["VR_BENCH_ASR_AUDIO"],device_index=0,compute_type="float16",num_beams=1,language="auto")
        import wave
        with wave.open(req["audio"],"rb") as wav:
            duration=wav.getnframes()/wav.getframerate()
        def run():
            results=[cuda_asr.transcribe(req) for _ in range(4)]
            assert all(r["segments"] for r in results)
            return {"audio_seconds":duration*4,"segments":sum(len(r["segments"]) for r in results),"text":results[0]["text"]}
        cuda_asr.transcribe(req)
    else:
        import torch, soundfile as sf
        torch.set_num_threads(4)
        torch.set_num_interop_threads(2)
        if kind=="demucs":
            sys.path.insert(0,str(Path(os.environ["VR_BENCH_RUNTIME"])/"submodule/demucs"))
            from demucs.api import Separator
            sep=Separator(model="htdemucs_ft",device="cuda",shifts=3,progress=False)
            data,rate=sf.read(os.environ["VR_BENCH_MIXTURE"],dtype="float32",always_2d=True)
            x=torch.from_numpy(np.ascontiguousarray(data.T))
            def run():
                random.seed(41);torch.manual_seed(41)
                with torch.inference_mode():_,stems=sep.separate_tensor(x,rate)
                torch.cuda.synchronize()
                assert all(torch.isfinite(v).all() for v in stems.values())
                return {"audio_seconds":len(data)/rate,"peak_allocated_mib":round(torch.cuda.max_memory_allocated()/2**20)}
            run()
        else:
            sys.path.insert(0,os.environ["VR_BENCH_RUNTIME"])
            sys.path.insert(0,str(Path(__file__).resolve().parent))
            import voxcpm_batch
            from backend.app.adapters import voxcpm
            net=voxcpm._load_model().tts_model
            cache=net.build_prompt_cache(reference_wav_path=os.environ["VR_BENCH_REFERENCE"])
            texts=["你好，欢迎观看。","这个结果需要仔细检查。","我们将使用不同长度的文本与参考音频，对批量语音合成进行验证。","如果希望提高视频配音吞吐量，就必须保证每条语音独立结束，并且让失败片段重新推理。"]
            items=[(texts[i%4],cache) for i in range(32)]
            def run():
                torch.manual_seed(41);np.random.seed(41);random.seed(41)
                torch.cuda.synchronize();torch.cuda.reset_peak_memory_stats()
                result=voxcpm_batch.synthesize(net,items)
                torch.cuda.synchronize()
                assert len(result)==32 and all(e is None and voxcpm_batch.valid(w) for w,e in result)
                return {"clips":len(result),"audio_seconds":sum(len(w)/net.sample_rate for w,e in result),"peak_allocated_mib":round(torch.cuda.max_memory_allocated()/2**20)}
            run()
    (root/f"{kind}.ready").touch()
    # Burst experiment uses two equal dubbing work units and one ASR burst
    # per trial. The controller releases units only at safe work boundaries.
    if os.environ.get("VR_BENCH_BURST")=="1":
        trials=int(os.environ["VR_BENCH_TRIALS"])
        modes=("parallel","asr_first","boundary_insert")
        for trial in range(trials):
            for mode in (modes if trial%2==0 else tuple(reversed(modes))):
                for unit in range(1 if kind=="asr" else 2):
                    tag=f"{kind}.{trial}.{mode}.{unit}"
                    while not (root/f"{tag}.go").exists():time.sleep(.025)
                    start=time.monotonic();result=run();end=time.monotonic()
                    result.update(kind=kind,mode=mode,trial=trial,unit=unit,seconds=end-start,start=start,end=end)
                    target=root/f"{tag}.json";pending=target.with_suffix(".pending")
                    pending.write_text(json.dumps(result,ensure_ascii=False));pending.replace(target)
        while not (root/"exit").exists():time.sleep(.05)
        return
    for mode in ("serial","parallel"):
        flag=root/f"{kind}.{mode}.go"
        while not flag.exists():time.sleep(.05)
        start=time.monotonic()
        result=run()
        end=time.monotonic()
        result.update(kind=kind,mode=mode,seconds=end-start,start=start,end=end)
        target=root/f"{kind}.{mode}.json"
        pending=target.with_suffix(".pending")
        pending.write_text(json.dumps(result,ensure_ascii=False))
        pending.replace(target)
    # Keep model residency constant for all comparisons.
    while not (root/"exit").exists():time.sleep(.1)

def query():
    rows=subprocess.check_output(["nvidia-smi","--query-gpu=memory.used,memory.total,utilization.gpu,memory.free","--format=csv,noheader,nounits"],text=True,timeout=5).splitlines()
    if len(rows)!=1:raise RuntimeError("single GPU required")
    return [int(x.strip()) for x in rows[0].split(",")]

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--child",choices=["asr","demucs","voxcpm"])
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--burst",action="store_true",help="compare parallel, ASR first and boundary insertion")
    p.add_argument("--trials",type=int,default=1,choices=[1,2,3])
    p.add_argument("--runtime",type=Path,default=Path("/DATA/videoroll-rust-youdub"))
    p.add_argument("--asr-model",type=Path,default=Path("/DATA/videoroll/data/models/whisper/large-v3"))
    p.add_argument("--asr-audio",type=Path)
    p.add_argument("--mixture",type=Path)
    p.add_argument("--reference",type=Path)
    p.add_argument("--voxcpm-model",type=Path,default=Path("/DATA/youdub-runtime/models/OpenBMB__VoxCPM2-modelscope-fp16"))
    p.add_argument("--asr-python",default="/DATA/videoroll-cuda-asr/venv/bin/python")
    p.add_argument("--youdub-python",default="/DATA/youdub-runtime/venv/bin/python")
    p.add_argument("--cuda-libraries",type=Path,default=Path("/DATA/youdub-runtime/venv/lib/python3.12/site-packages/nvidia"))
    a=p.parse_args()
    if a.child:return child(a.child,a.output)
    runtime=a.runtime.resolve(strict=True)
    for name in ("asr_audio","mixture","reference"):
        value=getattr(a,name)
        if value is None or not value.is_file():p.error("--"+name.replace("_","-")+" must be a local audio file")
    # Avoid abandoning GPU children if the controller is terminated.
    def terminate(signum,frame):raise SystemExit(128+signum)
    signal.signal(signal.SIGTERM,terminate)
    with (runtime/".videoroll-native-gpu.lock").open("a") as gpu,(runtime/".native-pipeline.lock").open("a") as pipeline:
        for gate in (gpu,pipeline):fcntl.flock(gate,fcntl.LOCK_EX|fcntl.LOCK_NB)
        used,total,util,free=query()
        if used>1024 or util or total<30000:raise RuntimeError("GPU not isolated")
        a.output.mkdir(parents=True,exist_ok=False)
        root=a.output
        env=os.environ.copy()
        env.update(HF_HUB_OFFLINE="1",TRANSFORMERS_OFFLINE="1",OMP_NUM_THREADS="4",MKL_NUM_THREADS="4",OPENBLAS_NUM_THREADS="1",VOXCPM_MODEL_DIR=str(a.voxcpm_model.resolve(strict=True)),VOXCPM_OPTIMIZE="false",VIDEOROLL_CUDA_ASR_MODEL_ROOT=str(a.asr_model.resolve(strict=True).parent),VIDEOROLL_CUDA_ASR_GPU_LOCK=str(root/"isolated-asr.lock"))
        env.update(VR_BENCH_RUNTIME=str(runtime),VR_BENCH_ASR_MODEL=str(a.asr_model.resolve(strict=True)),VR_BENCH_ASR_AUDIO=str(a.asr_audio.resolve(strict=True)),VR_BENCH_MIXTURE=str(a.mixture.resolve(strict=True)),VR_BENCH_REFERENCE=str(a.reference.resolve(strict=True)))
        if a.burst:
            env.update(VR_BENCH_BURST="1",VR_BENCH_TRIALS=str(a.trials))
        libs=a.cuda_libraries
        env["LD_LIBRARY_PATH"]=":".join(str(libs/p/"lib") for p in ("cublas","cudnn","cuda_runtime","nvjitlink"))
        kinds=["asr","demucs","voxcpm"]
        procs={}
        logs=[]
        peak=0; phase_peak={}
        def observe(phase):
            nonlocal peak
            used,total,util,free=query();peak=max(peak,used)
            phase_peak[phase]=max(phase_peak.get(phase,0),used)
            if free<3072:raise RuntimeError(f"GPU reserve below 3072 MiB: {used}/{total}")
            for k,p in procs.items():
                if p.poll() is not None:raise RuntimeError(f"{k} exited {p.returncode}, inspect log")
        def wait(paths,phase,seconds=180):
            deadline=time.monotonic()+seconds
            while not all(p.exists() for p in paths):
                observe(phase)
                if time.monotonic()>deadline:raise TimeoutError(phase)
                time.sleep(.25)
            observe(phase)
        try:
            for k in kinds:
                log=(root/f"{k}.log").open("w");logs.append(log)
                py=a.asr_python if k=="asr" else a.youdub_python
                procs[k]=subprocess.Popen([py,str(Path(__file__).resolve()),"--child",k,"--output",str(root)],env=env,stdout=log,stderr=log)
                wait([root/f"{k}.ready"],f"load_{k}")
                print("READY",k,query(),flush=True)
            if a.burst:
                results=[]
                modes=("parallel","asr_first","boundary_insert")
                for trial in range(a.trials):
                    for mode in (modes if trial%2==0 else tuple(reversed(modes))):
                        name=f"{trial}.{mode}"
                        tags=[f"{k}.{name}.{i}" for k in kinds for i in range(1 if k=="asr" else 2)]
                        asr=[tags[0]]
                        first=[f"{k}.{name}.0" for k in kinds[1:]]
                        second=[f"{k}.{name}.1" for k in kinds[1:]]
                        def release(tags):
                            for tag in tags:(root/f"{tag}.go").touch()
                        def await_units(tags):
                            wait([root/f"{tag}.json" for tag in tags],name,seconds=180)
                        start=time.monotonic()
                        if mode=="parallel":
                            release(tags)
                        elif mode=="asr_first":
                            release(asr);await_units(asr);release(first+second)
                        else:
                            release(first);await_units(first);release(asr);await_units(asr);release(second)
                        await_units(tags)
                        units=[json.loads((root/f"{tag}.json").read_text()) for tag in tags]
                        row={"trial":trial,"mode":mode,"wall_seconds":max(u["end"] for u in units)-start,
                             "asr_completion":units[0]["end"]-start,
                             "asr_compute":units[0]["seconds"],
                             "demucs_completion":max(u["end"] for u in units if u["kind"]=="demucs")-start,
                             "voxcpm_completion":max(u["end"] for u in units if u["kind"]=="voxcpm")-start,
                             "demucs_compute":sum(u["seconds"] for u in units if u["kind"]=="demucs"),
                             "voxcpm_compute":sum(u["seconds"] for u in units if u["kind"]=="voxcpm"),
                             "peak_mib":phase_peak[name],"units":units}
                        results.append(row)
                        assert row["units"][0]["text"]==results[0]["units"][0]["text"]
                        assert all(u.get("clips")==32 for u in units if u["kind"]=="voxcpm")
                        print("BURST",json.dumps({k:v for k,v in row.items() if k!="units"}),flush=True)
                        (root/"burst-results.json").write_text(json.dumps(results,ensure_ascii=False,indent=2))
                print("BURST_COMPLETE",json.dumps({"peak_mib":peak,"trials":a.trials}),flush=True)
                return
            for k in kinds:
                (root/f"{k}.serial.go").touch()
                wait([root/f"{k}.serial.json"],"serial_"+k)
                print((root/f"{k}.serial.json").read_text(),flush=True)
            for k in kinds:(root/f"{k}.parallel.go").touch()
            wait([root/f"{k}.parallel.json" for k in kinds],"parallel")
            results=[json.loads((root/f"{k}.{m}.json").read_text()) for m in ("serial","parallel") for k in kinds]
            for r in results[3:]: print(json.dumps(r,ensure_ascii=False),flush=True)
            summary={"peak_mib":peak,"phase_peak_mib":phase_peak,"serial_seconds":sum(r["seconds"] for r in results[:3]),"parallel_seconds":max(r["end"] for r in results[3:])-min(r["start"] for r in results[3:]),"results":results}
            assert results[0]["text"]==results[3]["text"]
            (root/"summary.json").write_text(json.dumps(summary,ensure_ascii=False,indent=2))
            print("SUMMARY",json.dumps({k:v for k,v in summary.items() if k!="results"}),flush=True)
        finally:
            (root/"exit").touch()
            for proc in procs.values():
                try:proc.wait(timeout=3)
                except subprocess.TimeoutExpired:proc.kill();proc.wait()
            for log in logs:log.close()

if __name__=="__main__":main()
