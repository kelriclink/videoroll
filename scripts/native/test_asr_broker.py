"""Black-box test of the compiled Rust broker with simulated model processes.

No production storage, model weights, GPU locks, API, or database are used.
Run: python3 scripts/native/test_asr_broker.py --binary /path/to/videoroll-v2
"""
import argparse
import concurrent.futures
import fcntl
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

FAKE = r'''#!/usr/bin/python3
import json,os,struct,sys,time
while True:
    head=sys.stdin.buffer.read(4)
    if not head:break
    n=struct.unpack(">I",head)[0]
    req=json.loads(sys.stdin.buffer.read(n))
    time.sleep(float(req.get("test_sleep",0)))
    response={"ok":True,"result":{"pid":os.getpid(),"engine":req.get("engine"),"segments":[]}}
    data=json.dumps(response).encode()
    sys.stdout.buffer.write(struct.pack(">I",len(data))+data)
    sys.stdout.buffer.flush()
'''

def connection(path, request):
    sock=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
    sock.settimeout(10)
    sock.connect(str(path))
    data=json.dumps(request).encode()
    sock.sendall(struct.pack(">I",len(data))+data)
    return sock

def rpc(path, request):
    with connection(path,request) as sock, sock.makefile("rb") as stream:
        head=stream.read(4)
        assert len(head)==4
        n=struct.unpack(">I",head)[0]
        return json.loads(stream.read(n))

def infer(engine, model, delay=.0):
    return {"op":"infer","timeout_ms":10000,"request":{
        "kind":"asr","engine":engine,"model_path":str(model),
        "device":"cuda" if engine=="cuda-whisper" else "CPU",
        "device_index":0,"test_sleep":delay}}

def snapshot(path):
    r=rpc(path,{"op":"status"})
    assert r["ok"],r
    return {b["engine"]:b for b in r["result"]["backends"]}

def until(fn, timeout=5):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        try:
            if (value:=fn()):return value
        except (OSError,AssertionError):pass
        time.sleep(.02)
    raise AssertionError("timed out waiting for expected state")

def alive(pid):
    try:return Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()[0]!="Z"
    except FileNotFoundError:return False

def test_dual_openvino(binary):
    """Isolated IPC test; mock native children, never allocates GPU memory."""
    with tempfile.TemporaryDirectory(prefix="vr-asr-dual-") as tmp:
        root=Path(tmp); path=root/".asr-broker-v1/ipc.sock"
        fake=root/"fake.py"; fake.write_text(FAKE); fake.chmod(0o700)
        int8=root/"whisper-large-v3-int8-ov"; int8.mkdir()
        fp16=root/"whisper-large-v3-fp16-ov"; fp16.mkdir()
        env={"PATH":os.environ["PATH"],"HOME":tmp,
             "VIDEOROLL_V2_STORAGE_ROOT":tmp,
             "VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":str(fake),
             "VIDEOROLL_V2_OPENVINO_CONCURRENCY":"2",
             "VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS":"2"}
        child=subprocess.Popen([str(binary.resolve()),"asr-broker","--root",tmp],
                               env=env,stdin=subprocess.PIPE,stdout=subprocess.DEVNULL)
        try:
            until(lambda:path.is_socket())
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                def request(model, delay=1.5):
                    r=infer("openvino",model,delay)
                    r["request"]["device"]="GPU.0"
                    return rpc(path,r)
                a,b=[pool.submit(request,int8) for _ in range(2)]
                active=until(lambda:(s if (s:=snapshot(path)["openvino"])["running"]==2 else None))
                assert active["max_concurrency"]==2,active
                ar,br=a.result(),b.result()
                assert ar["ok"] and br["ok"],(ar,br)
                assert ar["result"]["pid"]!=br["result"]["pid"],(ar,br)
                after=snapshot(path)["openvino"]
                assert after["completed"]==2 and len(after["residents"])<=1,after
                print("PASS INT8 two independent native children; at most one idle resident",flush=True)
                fast=pool.submit(request,int8,0.6)
                slow=pool.submit(request,int8,2.5)
                until(lambda:snapshot(path)["openvino"]["running"]==2)
                first=fast.result()
                assert first["ok"] and not slow.done(),first
                following=pool.submit(request,int8,0.2).result()
                assert following["ok"] and following["result"]["pid"]==first["result"]["pid"],(first,following)
                assert slow.result()["ok"]
                print("PASS warm INT8 child reused while sibling remains active",flush=True)
                a,b=[pool.submit(request,fp16) for _ in range(2)]
                active=until(lambda:(s if (s:=snapshot(path)["openvino"])["running"]==1 and s["queued"]==1 else None))
                assert active["max_concurrency"]==1,active
                ar,br=a.result(),b.result()
                assert ar["ok"] and br["ok"] and ar["result"]["pid"]==br["result"]["pid"],(ar,br)
                print("PASS FP16 stays serialized; warm child reused",flush=True)
                # The second inference has only 1s execution budget, but
                # must be allowed to wait >1s for the first serialized job.
                first=pool.submit(request,fp16,2.2)
                until(lambda:snapshot(path)["openvino"]["running"]==1)
                queued=infer("openvino",fp16,0.2)
                queued["request"]["device"]="GPU.0"
                queued["request"]["job_id"]="00000000-0000-4000-8000-000000000001"
                queued["timeout_ms"]=1000
                following=pool.submit(rpc,path,queued)
                pending=until(lambda:next(iter(snapshot(path)["openvino"].get("admission_waits",[])),None))
                assert pending["job_id"]==queued["request"]["job_id"],pending
                assert first.result()["ok"]
                assert following.result()["ok"],"inference deadline incorrectly included admission"
                after=snapshot(path)["openvino"]
                assert after["last_queue_wait_ms"]>=1000 and not after["admission_waits"],after
                print("PASS independent admission deadline and live per-job wait tracking",flush=True)
        finally:
            child.stdin.close()
            child.wait(timeout=10)


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--binary",required=True,type=Path)
    parser.add_argument("--idle-test",action="store_true",
        help="verify default reuse past the old 60s deadline and configured expiry")
    parser.add_argument("--dual-openvino-only",action="store_true")
    args=parser.parse_args()
    if args.dual_openvino_only:
        test_dual_openvino(args.binary)
        return
    with tempfile.TemporaryDirectory(prefix="vr-asr-broker-") as tmp:
        root=Path(tmp); path=root/".asr-broker-v1/ipc.sock"
        fake=root/"fake.py"; fake.write_text(FAKE);fake.chmod(0o700)
        model=root/"model";model.mkdir()
        runtime=root/"youdub";runtime.mkdir()
        # Predictable GPU readiness for the automatic policy, without
        # consulting or touching production accelerators.
        fake_smi=root/"nvidia-smi"
        fake_smi.write_text("#!/bin/sh\necho 20000\n")
        fake_smi.chmod(0o700)
        env={"PATH":str(root)+":"+os.environ["PATH"],"HOME":tmp,"VIDEOROLL_V2_STORAGE_ROOT":tmp,
             "VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":str(fake),
             "VIDEOROLL_V2_CUDA_ASR_PYTHON":sys.executable,
             "VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(fake),
             "VIDEOROLL_V2_YOUDUB_RUNTIME":str(runtime),
             "VIDEOROLL_V2_LOCAL_INFERENCE_IDLE_SECONDS":"30"}
        argv=[str(args.binary.resolve()),"asr-broker","--root",tmp]
        child=subprocess.Popen(argv,env=env,stdin=subprocess.PIPE,stdout=subprocess.DEVNULL)
        pids=[]
        try:
            until(lambda:path.is_socket())
            before=snapshot(path)
            assert all(b["completed"]==0 and not b["residents"] for b in before.values()),before
            assert path.stat().st_mode&0o777==0o600
            assert path.parent.stat().st_mode&0o777==0o700
            # Competing broker may not unlink the live socket.
            duplicate=subprocess.run(argv,input=b"",env=env,capture_output=True,timeout=5)
            assert duplicate.returncode!=0
            assert snapshot(path)==before
            def select(ov_jobs,cuda_jobs,ov=True,cuda=True):
                return rpc(path,{"op":"select","openvino":ov,"cuda":cuda,"ov_jobs":ov_jobs,"cuda_jobs":cuda_jobs})
            assert select(0,0)["result"]["engine"]=="cuda-whisper"
            assert select(0,1)["result"]["engine"]=="openvino"
            assert select(3,1)["result"]["engine"]=="cuda-whisper"
            with (runtime/".videoroll-native-gpu.lock").open("a") as gpu:
                fcntl.flock(gpu,fcntl.LOCK_EX)
                assert select(0,0)["result"]["engine"]=="openvino"
                assert select(0,0,ov=False)["result"]["engine"]=="cuda-whisper"
            fake_smi.write_text("#!/bin/sh\necho 5000\n")
            assert select(0,0)["result"]["engine"]=="openvino"
            assert not select(0,0,ov=False,cuda=False)["ok"]
            fake_smi.write_text("#!/bin/sh\necho 20000\n")
            print("PASS automatic backend policy, CUDA fence, memory headroom and unavailable models",flush=True)
            with concurrent.futures.ThreadPoolExecutor(3) as pool:
                a=pool.submit(rpc,path,infer("openvino",model,1.2))
                b=pool.submit(rpc,path,infer("cuda-whisper",model,1.2))
                until(lambda:all(x["running"]==1 for x in snapshot(path).values()))
                c=pool.submit(rpc,path,infer("openvino",model,.1))
                until(lambda:snapshot(path)["openvino"]["queued"]==1)
                ar=a.result();br=b.result();cr=c.result()
                assert ar["ok"] and br["ok"] and cr["ok"],(ar,br,cr)
                assert ar["result"]["pid"]==cr["result"]["pid"]
                assert ar["result"]["pid"]!=br["result"]["pid"]
                pids=[ar["result"]["pid"],br["result"]["pid"]]
            after=snapshot(path)
            assert after["openvino"]["completed"]==2 and after["cuda-whisper"]["completed"]==1
            assert all(x["running"]==0 and x["queued"]==0 and len(x["residents"])==1 for x in after.values()),after
            print("PASS concurrent OpenVINO/CUDA, same-backend serialization, resident reuse, counters",flush=True)
            # Close an active request: broker must cancel and kill only the
            # checked-out backend, leaving the other resident intact.
            s=connection(path,infer("openvino",model,5))
            until(lambda:snapshot(path)["openvino"]["running"]==1)
            s.close()
            until(lambda:snapshot(path)["openvino"]["canceled"]==1 and not alive(pids[0]))
            assert alive(pids[1])
            r=rpc(path,infer("openvino",model))
            assert r["ok"] and r["result"]["pid"]!=pids[0]
            pids.append(r["result"]["pid"])
            invalid=rpc(path,{"op":"infer","request":{"kind":"other"}})
            assert not invalid["ok"] and invalid["error_kind"]=="invalid",invalid
            print("PASS active cancellation, recovery, invalid request handling",flush=True)
            if args.idle_test:
                status=rpc(path,{"op":"status"})["result"]
                assert status["cuda_idle_seconds"]==300,status
                r=rpc(path,infer("cuda-whisper",model))
                assert r["ok"]
                warm_pid=r["result"]["pid"]
                pids.append(warm_pid)
                time.sleep(65)
                assert alive(warm_pid),"model evicted at old 60s deadline"
                r=rpc(path,infer("cuda-whisper",model))
                assert r["ok"] and r["result"]["pid"]==warm_pid
                print("PASS default 300s idle: resident reused after 65s",flush=True)
        finally:
            child.stdin.close()
            child.wait(timeout=10)
        until(lambda:not path.exists() and all(not alive(pid) for pid in pids))
        print("PASS parent EOF closes broker, socket and backend children",flush=True)
        if args.idle_test:
            env["VIDEOROLL_V2_CUDA_ASR_IDLE_SECONDS"]="30"
            child=subprocess.Popen(argv,env=env,stdin=subprocess.PIPE,stdout=subprocess.DEVNULL)
            try:
                until(lambda:path.is_socket())
                assert rpc(path,{"op":"status"})["result"]["cuda_idle_seconds"]==30
                r=rpc(path,infer("cuda-whisper",model))
                assert r["ok"]
                pid=r["result"]["pid"]
                time.sleep(20)
                r=rpc(path,infer("cuda-whisper",model))
                assert r["ok"] and r["result"]["pid"]==pid
                time.sleep(15)
                assert alive(pid),"old eviction timer was not canceled"
                until(lambda:not alive(pid) and not snapshot(path)["cuda-whisper"]["residents"],timeout=20)
                print("PASS configured idle timeout, timer reset, eventual child eviction",flush=True)
            finally:
                child.stdin.close();child.wait(timeout=10)

if __name__=="__main__":main()
