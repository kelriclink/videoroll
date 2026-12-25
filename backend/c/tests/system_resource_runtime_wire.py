#!/usr/bin/env python3
"""Actual normal C API listener with compile-time synthetic metric provider.
No live hardware or host metric reads. Compare the pinned extracted Rust
sample_uncached oracle in a further private mount namespace. PG is disposable
and Unix-only. Runtime HTTP auth, per-request DB profile and cache are real.
Run only after independent review of exact sources and artifact hashes.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import threading
import hashlib
from datetime import datetime, timezone
import json
import os
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from urllib.request import Request, urlopen
from urllib.error import HTTPError
from system_resource_envelope_differential import ORACLE, make, mount_synthetic
import canonical_import_presets_wire as wire
import source_recovery_differential as f
import subtitle_dictionary_differential as read

PATH="/api/v1/system/resources"

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream,"sha256").hexdigest()

def checked(path,key):
    p=path.resolve(strict=True)
    assert digest(p)==os.environ[key]
    return p

def namespace():
    for name in ("net","mnt"):
        current=os.readlink(f"/proc/self/ns/{name}")
        assert current!=os.environ[f"VR_RESOURCE_TEST_PARENT_{name.upper()}"]
        assert current!=os.readlink(f"/proc/1/ns/{name}")
    assert [i[1] for i in socket.if_nameindex()]==["lo"]
    for af in ("-4","-6"):
        assert json.loads(subprocess.check_output(["ip",af,"-j","route","show"],text=True))==[]
    assert not any(re.search(r" (shared|master|propagate_from):\d+( |$)", line.split(" - ",1)[0]) for line in Path("/proc/self/mountinfo").read_text().splitlines())
    allowed=sorted(os.sched_getaffinity(0));assert allowed
    os.sched_setaffinity(0,allowed[:min(4,len(allowed))])
    assert not any(k.startswith(("PG","DOCKER_")) or "proxy" in k.lower() for k in os.environ)

def request(port,headers,path=PATH):
    try:
        rsp=urlopen(Request(f"http://127.0.0.1:{port}{path}",headers=headers),timeout=12)
    except HTTPError as exc:
        rsp=exc
    with rsp:
        raw=rsp.read(65537);assert len(raw)<=65536
        def unique(pairs):
            obj={}
            for k,v in pairs:
                assert k not in obj
                obj[k]=v
            return obj
        return rsp.status,rsp.headers.get("Content-Type"),json.loads(raw,object_pairs_hook=unique)

def trace_check(instance,pg_socket,fixture):
    _,_,_,trace,argv=instance
    lines=[line for t in trace.parent.glob(trace.name+".*") for line in t.read_text().splitlines()]
    execs=[line for line in lines if "execve(" in line or "execveat(" in line]
    app=trace.parent
    directory=fixture/"bin"
    allowed=[argv,*[[str(directory/"df"),"-Pk","--",str(path)] for path in ("/",app)],
             *[[str(directory/"nvidia-smi"),query,"--format=csv,noheader,nounits"] for query in (
              "--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw",
              "--query-compute-apps=pid,used_memory")],
             *[[str(directory/"intel_gpu_top"),"-J","-s","200","-d","drm:/dev/dri/renderD"+n,"-o","-"] for n in ("128","129")],
             *[["/usr/bin/cat",str(fixture/name)] for name in ("df_root","df_media","gpu","procs","pmu")],
             ["/usr/bin/sleep","3"]]
    def prefix(a):return "execve("+json.dumps(a[0])+", ["+", ".join(json.dumps(v) for v in a)+"], "
    assert all(line.endswith("= 0") and any(line.startswith(prefix(a)) for a in allowed) for line in execs),execs
    assert sum(line.startswith(prefix(argv)) for line in execs)==1
    conns=[line for line in lines if "connect(" in line]
    pg='sa_family=AF_UNIX, sun_path='+json.dumps(str(pg_socket/".s.PGSQL.5432"))+'}'
    nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"}'
    assert any(pg in line for line in conns)
    assert all(pg in line or (nscd in line and "= -1 ENOENT" in line) for line in conns)

def normalize(obj):
    assert set(obj)=={"sampled_at","cpu","memory","cgroup_memory","intel_gpu","nvidia_gpu","cuda_readiness","disks"}
    obj=dict(obj)
    assert obj["sampled_at"] and isinstance(obj["sampled_at"],str)
    obj["sampled_at"]="<time>"
    if obj["nvidia_gpu"] is not None:
        obj["nvidia_gpu"]=dict(obj["nvidia_gpu"])
        assert obj["nvidia_gpu"]["sampled_at"]
        obj["nvidia_gpu"]["sampled_at"]="<time>"
    return obj

def oracle_inner(root,oracle,key,hostns):
    ns=os.readlink("/proc/self/ns/mnt")
    assert ns!=hostns and ns!=os.readlink("/proc/1/ns/mnt")
    assert not any(re.search(r" (shared|master|propagate_from):\d+( |$)", line.split(" - ",1)[0]) for line in Path("/proc/self/mountinfo").read_text().splitlines())
    pidns=os.readlink("/proc/self/ns/pid")
    netns=os.readlink("/proc/self/ns/net")
    mounted=mount_synthetic(root,ns,pidns,netns)
    print(subprocess.check_output([str(oracle),key],cwd=root,env={"PATH":str(mounted)},text=True).strip())

def reference(root,oracle,key):
    data=subprocess.check_output(["unshare","--mount","--propagation","private",
        sys.executable,str(Path(__file__).resolve()),"--oracle-inner",str(root),str(oracle),key,
        os.readlink("/proc/self/ns/mnt")],text=True,timeout=24)
    return json.loads(data)["http"]

def snapshot(pg):
    # Same all-table count/MD5 projection as borrowed snapshot; two SQL
    # read-only calls rather than spawning one Docker CLI per table.
    tables=json.loads(pg.sql("SELECT coalesce(json_agg(tablename ORDER BY tablename),'[]') FROM pg_tables WHERE schemaname='public'"))
    assert tables and all(re.fullmatch(r"[a-z0-9_]+",t) for t in tables)
    union=" UNION ALL ".join(
        f"SELECT '{name}'::text AS name,count(*)::text || ':' || md5(coalesce(string_agg(to_jsonb(t)::text,E'\\n' ORDER BY to_jsonb(t)::text),'')) AS digest FROM public.\"{name}\" t"
        for name in tables)
    raw=pg.sql("SELECT json_agg(json_build_array(name,digest) ORDER BY name) FROM ("+union+") s")
    records=json.loads(raw)
    assert [row[0] for row in records]==tables
    return hashlib.sha256(json.dumps(records,separators=(",",":")).encode()).hexdigest()

def nvidia_age(body):
    sampled=datetime.fromisoformat(body["nvidia_gpu"]["sampled_at"])
    return (datetime.now(timezone.utc)-sampled).total_seconds()

def exercise_cache_and_pressure(instance,fixture,body):
    port=instance[2]
    ready=fixture/"readiness"
    now=int(time.time())
    fresh={"ready":True,"sampled_at_unix":now,"reason":"synthetic"}
    ready.write_text(json.dumps(fresh))
    time.sleep(3.1)
    code,_,updated=request(port,read.API)
    assert code==200 and updated["sampled_at"]!=body["sampled_at"]
    assert updated["cuda_readiness"]==fresh and updated["nvidia_gpu"]==body["nvidia_gpu"]
    ready.write_text("{")
    time.sleep(3.1)
    code,_,updated=request(port,read.API)
    assert code==200 and updated["cuda_readiness"]=={"ready":None,"reason":"invalid_probe"}
    ready.unlink()
    # Expire both caches, then trigger bounded timeout in the fake disk command.
    # All admitted requests may share one sampler; bounded admission remains
    # independent of /health. The fifth and higher request must see busy.
    time.sleep(4.1)
    df=fixture/"bin/df"
    original=df.read_text()
    df.write_text(original.replace("case \"$3\" in","/usr/bin/sleep 3\ncase \"$3\" in"))
    barrier=threading.Barrier(9)
    def pending():
        barrier.wait(timeout=4)
        return request(port,read.API)
    with ThreadPoolExecutor(max_workers=8) as pool:
        jobs=[pool.submit(pending) for _ in range(8)]
        barrier.wait(timeout=4);time.sleep(.2)
        assert wire.request(port,"/health")[0]==200
        outcomes=[job.result(timeout=12) for job in jobs]
    assert any(status==503 and obj=={"detail":"resource sampling busy"} for status,_,obj in outcomes)
    successes=[obj for status,_,obj in outcomes if status==200]
    assert successes and all(obj["cuda_readiness"]=={"ready":None,"reason":"probe_not_available"} for obj in successes)
    assert all(obj["disks"]==[None,None] for obj in successes)
    assert successes[0]["nvidia_gpu"]!=body["nvidia_gpu"]
    # A client that disconnects must not impede health or future service.
    time.sleep(3.1)
    with socket.create_connection(("127.0.0.1",port),timeout=2) as client:
        headers="".join(f"{k}: {v}\r\n" for k,v in read.API.items())
        client.sendall(f"GET {PATH} HTTP/1.1\r\nHost: localhost\r\n{headers}Connection: close\r\n\r\n".encode())
        time.sleep(.15)
    assert wire.request(port,"/health")[0]==200
    df.write_text(original)
    time.sleep(2.2)
    time.sleep(3.1)
    code,_,obj=request(port,read.API)
    assert code==200 and any(item is not None for item in obj["disks"])

def actual(binary,oracle):
    namespace()
    with tempfile.TemporaryDirectory(prefix="vr-resource-probe-",dir="/tmp") as tmp:
        root=Path(tmp)
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C"}
        pg=wire.PrivatePG(root,env)
        try:
            db=pg.start()
            for index,(key,changes) in enumerate((
                ("N",{"gpu":None,"procs":None,"readiness":None}),
                ("V/dev/dri/renderDabc",{}),
                ("V/dev/dri/renderD128",{"exists":None}),
                ("V/dev/dri/renderD128",{"vendor":"0x10de"}),
                ("V/dev/dri/renderD128",{}),
                ("V/dev/dri/renderD129",{"pmu":"[{},{}]","driver":None,"pci":None}),
                ("N",{"memory.max":"max","memory.limit":"100","memory.usage":"150","cpu.max":"max 100000","cpu.quota":"50000","cpu.period":"100000"}),
                ("N",{"meminfo":None,"loadavg":None,"df_media":None}))) :
                fixture=root/f"case{index}";fixture.mkdir()
                app=root/f"app{index}";app.mkdir()
                make(fixture,changes)
                # Freeze the clock-relative readiness specimen in stale state.
                # Extracted oracle uses a fixed clock; both stale cases retain
                # sampled_at_unix and reason. Missing file tested separately.
                ready=fixture/"readiness"
                if ready.exists():ready.write_text('{"ready":true,"sampled_at_unix":1}')
                for pid,role in ((1,"synthetic CUDA_ASR"),(2,"synthetic demucs"),(3,"synthetic resident")):
                    d=fixture/"proc"/str(pid);d.mkdir();(d/"cmdline").write_text(role)
                for script in (fixture/"bin").iterdir():
                    if script.name.startswith("."):continue
                    raw=script.read_text()
                    for name in ("df_root","df_media","gpu","procs","pmu"):
                        raw=raw.replace("cat "+name,"cat "+shlex.quote(str(fixture/name)))
                    raw=raw.replace('"/synthetic media;not-a-shell")',f'"/synthetic media;not-a-shell"|{shlex.quote(str(app))})')
                    script.write_text(raw)
                value=json.dumps({"use_intel_gpu":key!="N"})
                pg.docker("exec",pg.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                    "-c",f"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile','{value}'::jsonb,5) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=5",stdout=subprocess.DEVNULL)
                expected=reference(fixture,oracle,key)
                if expected["disks"][1]:expected["disks"][1]["path"]=str(app)
                case_env=dict(env,VR_RESOURCE_TEST_ROOT=str(fixture),
                    VR_RESOURCE_TEST_PARENT_MNT=os.environ["VR_RESOURCE_TEST_PARENT_MNT"],
                    VR_RESOURCE_TEST_PARENT_NET=os.environ["VR_RESOURCE_TEST_PARENT_NET"],
                    INTEL_GPU_RENDER_DEVICE=key[1:] if key!="N" else "")
                before=snapshot(pg)
                instance=wire.launch(binary,app,db,f.TOKEN,case_env)
                try:
                    assert request(instance[2],{})[0]==401
                    status,mime,body=request(instance[2],read.API)
                    assert status==200 and mime.startswith("application/json")
                    assert normalize(body)==normalize(expected),(index,normalize(body),normalize(expected))
                    anchor=time.monotonic(); age_at_anchor=nvidia_age(body) if body["nvidia_gpu"] else None
                    print(f"case {index}: full source-oracle envelope matched",flush=True)
                    # Whole completed snapshot must hit cache on next request.
                    assert request(instance[2],read.API)[2]==body
                    assert snapshot(pg)==before
                    if index==4:
                        exercise_cache_and_pressure(instance,fixture,body)
                        # refresh local body used in the profile change assertion
                        body=request(instance[2],read.API)[2]
                        anchor=time.monotonic();age_at_anchor=nvidia_age(body)
                        assert snapshot(pg)==before
                    # Profile changes must invalidate the full cache even if
                    # still fresh; NVIDIA's independent cache stays unchanged.
                    if key!="N":
                        pg.docker("exec",pg.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                            "-c","UPDATE app_settings SET value_json='{\"use_intel_gpu\":false}'::jsonb WHERE key='subtitle.auto_profile'",
                            stdout=subprocess.DEVNULL)
                        after=snapshot(pg)
                        # Establish that this is a real independent cache hit
                        # rather than silently expecting equality after 10s TTL.
                        age=age_at_anchor+time.monotonic()-anchor
                        assert 0<=age<8.5,("profile cache precondition",index,age)
                        print(f"case {index}: NVIDIA cache age {age:.3f}s before profile switch request",flush=True)
                        status2,_,body2=request(instance[2],read.API)
                        assert status2==200 and body2["intel_gpu"] is None
                        assert body2["sampled_at"]!=body["sampled_at"],("full cache key not refreshed",index)
                        assert body2["nvidia_gpu"]==body["nvidia_gpu"],("NVIDIA cache mismatch",index,age)
                        assert snapshot(pg)==after,("profile switch mutated private DB",index)
                    print(f"case {index}: cache/profile/DB passed",flush=True)
                finally:
                    wire.stop(instance)
                    trace_check(instance,pg.socket,fixture)
            print("PASS 8 synthetic full GET resource snapshots, auth, profile-key refresh, both cache expiries, readiness, timeout/pressure/health/disconnect, unchanged private PG and exact argv trace")
        finally:pg.close()

def main():
    if len(sys.argv)>1 and sys.argv[1]=="--oracle-inner":
        oracle_inner(Path(sys.argv[2]),Path(sys.argv[3]),sys.argv[4],sys.argv[5]);return
    parser=argparse.ArgumentParser()
    parser.add_argument("--prepare",type=Path);parser.add_argument("--binary",type=Path);parser.add_argument("--oracle",type=Path)
    args=parser.parse_args()
    if args.prepare:
        # Existing oracle is built from exact current original source.
        args.prepare.write_text(ORACLE);return
    assert args.binary and args.oracle and sys.flags.optimize==0
    actual(checked(args.binary,"VIDEOROLL_B72_C_SHA256"),checked(args.oracle,"VIDEOROLL_B72_ORACLE_SHA256"))
if __name__=="__main__":main()