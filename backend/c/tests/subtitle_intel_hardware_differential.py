#!/usr/bin/env python3
"""Actual original Rust/C Intel GET, entirely synthetic DRM and native IPC.
Private root-owned worktree-sibling specimen, mount + net isolation, disposable Unix PG.
Never use a real native executable, actual GPU or provider. Reviewed exact
source and binary SHA-256 are mandatory.
"""
import concurrent.futures as cf
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import socket
import signal
import shutil
import subprocess
import tempfile
import threading
import time
from urllib.parse import quote
import canonical_import_presets_wire as wire

P="/subtitle/hardware/intel"
TOKEN=secrets.token_hex(32)
SECRET=secrets.token_hex(32)
API={"x-videoroll-v2-internal-token":TOKEN}
HMAC={"x-videoroll-internal-token":"v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()}
MOCK=r'''#!/usr/bin/python3
import json,os,struct,sys,time
from pathlib import Path
assert sys.argv[1:]==["--serve"]
assert "DATABASE_URL" not in os.environ and "INTERNAL_API_SECRET" not in os.environ
assert "VIDEOROLL_V2_INTERNAL_TOKEN" not in os.environ
assert "VIDEOROLL_TEST_FORBIDDEN" not in os.environ
assert os.environ["HF_HUB_OFFLINE"]==os.environ["TRANSFORMERS_OFFLINE"]=="1"
home=Path(os.environ["HOME"])
root=home.parent
ov=root/"openvino"
assert os.environ["OPENVINO_INSTALL_DIR"]==os.environ["VIDEOROLL_OPENVINO_RUNTIME"]==str(ov)
assert os.environ["VIDEOROLL_SILERO_RUNTIME"]==str(root/"silero")
assert os.environ["LD_LIBRARY_PATH"]==str(ov/"runtime/3rdparty/tbb/lib")+":"+str(ov/"runtime/lib/intel64")
assert os.environ["VIDEOROLL_LOCAL_GPU_LOCK"]==str(root/"fixture.lock")
assert os.environ["VIDEOROLL_LOCAL_GPU_SLOTS"]=="2"
n=struct.unpack(">I",sys.stdin.buffer.read(4))[0]
assert n==18 and sys.stdin.buffer.read(n)==b'{"kind":"devices"}'
mode=(home/"mode").read_text()
with (home/"calls").open("a") as out:out.write("devices\n")
if mode=="slow":time.sleep(2);mode="gpu"
if mode=="timeout":time.sleep(25)
if mode=="truncated":
    sys.stdout.buffer.write(struct.pack(">I",20)+b"{}");sys.stdout.buffer.flush();sys.exit()
if mode in ("zero","oversize"):
    sys.stdout.buffer.write(struct.pack(">I",0 if mode=="zero" else 12*1024*1024+1));sys.stdout.buffer.flush();time.sleep(25)
frames={
    "gpu":b'{"ok":true,"result":{"devices":["CPU","GPU.0"]}}',
    "cpu":b'{"ok":true,"result":{"devices":["gpu","CPU",42,""]}}',
    "mixed":b'{"ok":true,"result":{"devices":[null,4,"GPU-any",{"x":true}]}}',
    "arbitrary":b'{"ok":false,"ok":true,"result":{"devices":{"a":1,"a":2,"b":[true,null]}}}',
    "null":b'{"ok":true,"result":{"devices":null}}',
    "missingdevices":b'{"ok":true,"result":42}',
    "nullresult":b'{"ok":true,"result":null}',
    "failed":b'{"ok":false,"error":"synthetic-secret-marker"}',
    "invalid":b'{"ok":true,"result":',
    "missingresult":b'{"ok":true}',
    "wrongtype":b'{"ok":1,"result":{"devices":["GPU"]}}',
    "deep":b'{"ok":true,"result":'+b'['*128+b'0'+b']'*128+b'}'
}
msg=frames[mode]
sys.stdout.buffer.write(struct.pack(">I",len(msg))+msg);sys.stdout.buffer.flush()
# A valid response must be sufficient; neither parent may wait for EOF.
time.sleep(25)
'''

def digest(path):
    with path.open("rb") as src:return hashlib.file_digest(src,"sha256").hexdigest()

def artifact(key,hashkey):
    p=Path(os.environ[key]).resolve(strict=True)
    assert p.is_file() and digest(p)==os.environ[hashkey]
    return p

def private_namespace():
    for kind in ("net","mnt"):
        current=os.readlink(f"/proc/self/ns/{kind}")
        assert current!=os.environ[f"VR_INTEL_PARENT_{kind.upper()}"]
        assert current!=os.readlink(f"/proc/1/ns/{kind}")
    assert [i[1] for i in socket.if_nameindex()]==["lo"]
    for version in ("-4","-6"):
        assert json.loads(subprocess.check_output(["ip",version,"-j","route","show"],text=True))==[]
    assert not any(re.search(r" (shared|master|propagate_from):\d+( |$)",line.split(" - ",1)[0]) for line in Path("/proc/self/mountinfo").read_text().splitlines())
    assert not any(k.startswith(("PG","DOCKER_")) or "proxy" in k.lower() for k in os.environ)

def trusted_root(path):
    for directory in [path,*path.parents]:
        st=directory.stat()
        assert st.st_uid==0 and not (st.st_mode&0o22) and directory.is_dir() and not directory.is_symlink()

def request(port,path,headers,timeout=13):
    conn=http.client.HTTPConnection("127.0.0.1",port=port,timeout=timeout)
    try:
        conn.request("GET",path,headers=headers)
        rsp=conn.getresponse();raw=rsp.read(65537)
        assert len(raw)<=65536 and rsp.getheader("Content-Type")=="application/json"
        def unique(pairs):
            result={}
            for k,v in pairs:
                assert k not in result;result[k]=v
            return result
        return rsp.status,json.loads(raw,object_pairs_hook=unique)
    finally:conn.close()

def launch(binary,home,db,role,env):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    argv=[str(binary),"api"] if role=="api" else [str(binary),"service","subtitle-service"]
    trace=home/"trace"
    api_env=dict(env,HOME=str(home),DATABASE_URL=db,VIDEOROLL_V2_STORAGE_ROOT=str(home),
        VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=TOKEN,
        INTERNAL_API_SECRET=SECRET,VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
        VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
        VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false",
        VIDEOROLL_TEST_FORBIDDEN="synthetic-only")
    log=(home/"api.log").open("wb")
    try:
        process=subprocess.Popen(["strace","-ff","-qq","-s","4096","-e","trace=execve,execveat,connect,prctl,kill,wait4,waitid,setpgid",
            "-o",str(trace),*argv],env=api_env,stdout=log,stderr=log,start_new_session=True)
    except BaseException:log.close();raise
    return (process,log,port,trace,argv)

def ready(instance):
    process,_,port,*_=instance
    for _ in range(150):
        assert process.poll() is None,"traced API exited"
        try:
            if request(port,"/health",{},2)[0]==200:return
        except OSError:pass
        time.sleep(.1)
    raise AssertionError("traced API unavailable")

def stop_owned(instance):
    process,log,*_=instance
    # Only this harness waits for the traced session leader. While it is
    # unreaped, its PID cannot be reused. No numeric signal after poll()
    # observes completion. A forced teardown or unexpected exit is a hold.
    try:
        if process.poll() is not None:
            raise RuntimeError("fixture API exited before owned shutdown")
        assert os.getpgid(process.pid)==process.pid
        os.killpg(process.pid,signal.SIGTERM)
        try:process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            if process.poll() is None:
                assert os.getpgid(process.pid)==process.pid
                os.killpg(process.pid,signal.SIGKILL)
                process.wait(timeout=5)
            raise RuntimeError("fixture API forced shutdown; retained evidence")
        # After reaping, never deliver another signal. Zero-signal existence
        # check only; uncertainty about group reuse/remaining members is hold.
        deadline=time.monotonic()+3
        while True:
            try:os.killpg(process.pid,0)
            except ProcessLookupError:break
            if time.monotonic()>=deadline:raise RuntimeError("fixture API group absence unproven")
            time.sleep(.05)
    finally:log.close()

def traced_children_absent(instance):
    # Separate safety proof from protocol/argv equality. -ff traces every
    # ordinary child/thread; our fixed mock never forks or detaches. Require
    # a main exec record and absence of every traced identity, including
    # C's private child process group. A reused PID is uncertainty, not safe.
    _,_,_,trace,argv=instance
    per_pid={int(path.name.rsplit(".",1)[1]):path.read_text().splitlines()
        for path in sorted(trace.parent.glob(trace.name+".*"))}
    prefix="execve("+json.dumps(argv[0])+", ["+", ".join(json.dumps(v) for v in argv)+"], "
    assert any(line.startswith(prefix) and line.endswith("= 0") for records in per_pid.values() for line in records)
    assert per_pid and all(pid>1 for pid in per_pid)
    deadline=time.monotonic()+3
    while True:
        still_present=[]
        for pid in per_pid:
            try:os.kill(pid,0)
            except ProcessLookupError:continue
            still_present.append(pid)
        if not still_present:return
        if time.monotonic()>=deadline:raise RuntimeError("traced fixture identity absence unproven")
        time.sleep(.05)

def trace_check(instance,pg_socket,mock,expected_mock,c_runtime):
    _,_,_,trace,argv=instance
    per_pid={int(path.name.rsplit(".",1)[1]):path.read_text().splitlines() for path in sorted(trace.parent.glob(trace.name+".*"))}
    lines=[line for records in per_pid.values() for line in records]
    execs=[line for line in lines if re.search(r"execve(?:at)?\(",line)]
    def prefix(a):return "execve("+json.dumps(a[0])+", ["+", ".join(json.dumps(v) for v in a)+"], "
    allowed=[argv,[str(mock),"--serve"]]
    assert all(line.endswith("= 0") and any(line.startswith(prefix(a)) for a in allowed) for line in execs),execs
    assert sum(line.startswith(prefix(argv)) for line in execs)==1
    assert sum(line.startswith(prefix(allowed[1])) for line in execs)==expected_mock
    if c_runtime:
        mock_pids=[pid for pid,records in per_pid.items() if any(line.startswith(prefix(allowed[1])) for line in records)]
        assert len(mock_pids)==expected_mock
        for pid in mock_pids:
            assert any("prctl(PR_SET_PDEATHSIG, SIGKILL" in line and line.endswith("= 0") for line in per_pid[pid])
            assert any(line.startswith(f"kill(-{pid}, SIGKILL)") for line in lines)
            assert any(line.startswith(f"wait4({pid},") and line.endswith(f"= {pid}") for line in lines),pid
    conns=[line for line in lines if "connect(" in line]
    pg='sa_family=AF_UNIX, sun_path='+json.dumps(str(pg_socket/".s.PGSQL.5432"))+'}'
    nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"}'
    assert any(pg in line for line in conns)
    assert all(pg in line or (nscd in line and "= -1 ENOENT" in line) for line in conns)

class PrivatePG(wire.PrivatePG):
    LABEL="org.videoroll.fixture.b75"
    IMAGE="pgvector/pgvector:pg18"
    def __init__(self,root,env):
        super().__init__(root,env)
        self.owner=secrets.token_hex(16)
        self.name="vr-b75-intel-"+self.owner
    def listed(self):
        out=self.docker("ps","-a","--no-trunc","--filter","name=^/"+self.name+"$",
            "--format","{{.ID}}",stdout=subprocess.PIPE,text=True).stdout.splitlines()
        assert len(out)<=1 and all(re.fullmatch(r"[0-9a-f]{64}",v) for v in out)
        return out[0] if out else None
    def verify(self,ident):
        info=json.loads(self.docker("inspect",ident,stdout=subprocess.PIPE,text=True).stdout)[0]
        assert info["Id"]==ident and info["Name"]=="/"+self.name
        assert info["Config"]["Image"]==self.IMAGE
        assert info["Config"]["Labels"].get(self.LABEL)==self.owner
        assert info["HostConfig"]["NetworkMode"]=="none" and not info["HostConfig"]["PortBindings"]
        binds=[m for m in info["Mounts"] if m["Type"]=="bind"]
        assert len(binds)==1 and binds[0]["Source"]==str(self.socket) and binds[0]["Destination"]=="/var/run/postgresql"
        assert binds[0]["RW"] is True
        assert not self.container or self.container==ident
    def start(self):
        self.socket.mkdir(mode=0o777);self.socket.chmod(0o777)
        assert self.listed() is None
        result=self.docker("create","--pull=never","--network","none","--name",self.name,
            "--label",self.LABEL+"="+self.owner,"-v",str(self.socket)+":/var/run/postgresql",
            "-e","POSTGRES_PASSWORD="+self.secret,self.IMAGE,stdout=subprocess.PIPE,text=True)
        ident=result.stdout.strip()
        assert re.fullmatch(r"[0-9a-f]{64}",ident)
        self.container=ident;self.verify(ident)
        self.docker("start",ident,stdout=subprocess.DEVNULL);self.verify(ident)
        for _ in range(120):
            check=subprocess.run(
                ["docker","--host","unix:///var/run/docker.sock","exec",ident,"pg_isready","-h","127.0.0.1","-U","postgres"],
                env=self.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=5)
            if check.returncode==0 and (self.socket/".s.PGSQL.5432").is_socket():break
            time.sleep(.25)
        else:raise RuntimeError("private Unix PG not ready")
        for file in [wire.ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",
                     *sorted((wire.ROOT/"migrations/sql").glob("*.sql"))]:
            with file.open("rb") as src:
                self.docker("exec","-i",ident,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1",
                    stdin=src,stdout=subprocess.DEVNULL)
        return "postgresql://postgres:"+self.secret+"@localhost/postgres?host="+quote(str(self.socket),safe="")
    def close(self):
        ident=self.listed()
        if ident:
            self.verify(ident)
            self.docker("rm","-f","-v",ident,stdout=subprocess.DEVNULL)
        assert self.listed() is None,"private PG absence unproven"
        self.container=None
        print("PASS exact owned private PG absence",self.name,flush=True)

DRM=Path("/sys/class/drm")
def mount_identity():
    # Metadata only, never read any real host DRM attribute.
    st=DRM.stat()
    rows=tuple(line for line in Path("/proc/self/mountinfo").read_text().splitlines()
        if line.split(" - ",1)[0].split()[4]==str(DRM))
    return (st.st_dev,st.st_ino,rows)
def restore_mount(fake,baseline):
    current=mount_identity()
    if current!=baseline:
        assert DRM.samefile(fake),"refuse unmount: not exact owned synthetic DRM"
        assert len(current[2])==len(baseline[2])+1 and set(baseline[2]).issubset(current[2])
        subprocess.run(["/usr/bin/umount",str(DRM)],check=True)
    assert mount_identity()==baseline,"private mount restoration unproven"
    print("PASS exact private DRM mount restoration",flush=True)

def full_snapshot(pg):
    tables=json.loads(pg.sql("SELECT coalesce(json_agg(tablename ORDER BY tablename),'[]') FROM pg_tables WHERE schemaname='public'"))
    assert tables and all(re.fullmatch(r"[a-z0-9_]+",name) for name in tables)
    union=" UNION ALL ".join(
        f"SELECT '{name}'::text AS name,count(*)::text || ':' || md5(coalesce(string_agg(to_jsonb(t)::text,E'\\n' ORDER BY to_jsonb(t)::text),'')) AS digest FROM public.\"{name}\" t"
        for name in tables)
    result=json.loads(pg.sql("SELECT json_agg(json_build_array(name,digest) ORDER BY name) FROM ("+union+") s"))
    assert [row[0] for row in result]==tables
    return hashlib.sha256(json.dumps(result,separators=(",",":")).encode()).hexdigest()

def expected(node,available=True,pci="0x56a5",driver="i915",slot="0000:03:00.0",
             devices=None,error="local inference runtime not configured",missing=False):
    detail=("未找到渲染设备："+str(node)) if missing else ("检测到 Intel DRM 渲染设备" if available else "渲染设备不是 Intel PCI 设备")
    if missing:
        error="native Rust does not load the Python OpenVINO runtime"
        available=False;pci=driver=slot=None
    if error is not None:devices=[]
    gpu=isinstance(devices,list) and any(isinstance(x,str) and x.startswith("GPU") for x in devices)
    return {"checked":True,"available":available,"render_device":str(node),"model_name":None,
        "driver":driver,"pci_slot":slot,"pci_id":pci,"detail":detail,
        "openvino_devices":devices,"openvino_gpu_available":gpu,"openvino_error":error}

def main():
    assert sys_flags_unoptimized()
    private_namespace()
    rust=artifact("VIDEOROLL_RUST_TEST_BINARY","VIDEOROLL_B75_RUST_SHA256")
    c=artifact("VIDEOROLL_C_TEST_BINARY","VIDEOROLL_B75_C_SHA256")
    trusted_root(Path("/opt/.webcodex-worktrees"))
    root=Path(tempfile.mkdtemp(prefix="vr-intel-device-",dir="/opt/.webcodex-worktrees"))
    owned=root.stat();owned_identity=(owned.st_dev,owned.st_ino)
    success=False;cleanup_proven=False
    print("Owned synthetic fixture root:",root,flush=True)
    try:
        trusted_root(root)
        fake=root/"drm";fake.mkdir()
        slot=root/"pci"/"0000:03:00.0";slot.mkdir(parents=True)
        driver=root/"driver"/"i915";driver.mkdir(parents=True)
        node=root/"renderD128";node.touch()
        (fake/"renderD128").mkdir();(fake/"renderD128/device").symlink_to(slot)
        (slot/"driver").symlink_to(driver)
        (slot/"vendor").write_text("  0X8086\n")
        (slot/"device").write_text("\u30000x56a5\n")
        (root/"openvino/runtime/3rdparty/tbb/lib").mkdir(parents=True)
        (root/"openvino/runtime/lib/intel64").mkdir(parents=True)
        (root/"silero").mkdir()
        mock=root/"native-device-mock";mock.write_text(MOCK);mock.chmod(0o700)
        env={"PATH":"/usr/bin:/bin","HOME":str(root),"LC_ALL":"C"}
        configured=dict(env,SUBTITLE_INTEL_GPU_RENDER_DEVICE=str(node),
            VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE=str(mock),VIDEOROLL_C_INFERENCE=str(mock),
            VIDEOROLL_V2_OPENVINO_RUNTIME=str(root/"openvino"),
            VIDEOROLL_V2_SILERO_RUNTIME=str(root/"silero"),
            VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK=str(root/"fixture.lock"),
            VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS="2")
        pg=PrivatePG(root,dict(env,PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"))
        instances=[];cleanup_errors=[];stop_uncertainty=[]
        baseline=mount_identity();mount_attempted=False
        def finalize(item):
            instance,home,role=item
            # Independently stop and inspect trace for every admitted child,
            # even if an earlier case/cleanup fails. Never retry a stale PID.
            try:stop_owned(instance)
            except Exception as exc:
                stop_uncertainty.append(str(home.name)+": stop "+type(exc).__name__)
            try:traced_children_absent(instance)
            except Exception as exc:
                stop_uncertainty.append(str(home.name)+": traced absence "+type(exc).__name__)
            try:trace_check(instance,pg.socket,mock,count(item),instance[4][0]==str(c))
            except Exception as exc:cleanup_errors.append(str(home.name)+": trace "+type(exc).__name__)
            instances.remove(item)
        try:
            db=pg.start();pg.verify(pg.container)
            before=full_snapshot(pg)
            mount_attempted=True
            subprocess.run(["/usr/bin/mount","--bind",str(fake),str(DRM)],check=True)
            assert DRM.samefile(fake) and len(mount_identity()[2])==len(baseline[2])+1
            assert Path("/sys/class/drm/renderD128/device/vendor").samefile(slot/"vendor")
            def group(name,values,which=(rust,c)):
                members=[]
                for binary in which:
                    for role in ("api","service"):
                        home=root/f"{name}-{('rust' if binary==rust else 'c')}-{role}";home.mkdir()
                        (home/"mode").write_text("gpu")
                        instance=launch(binary,home,db,role,values)
                        item=(instance,home,role);members.append(item);instances.append(item)
                        ready(instance)
                return members
            def setmode(members,mode):
                for _,home,_ in members:(home/"mode").write_text(mode)
            def call(item,auth=True):
                inst,_,role=item
                return request(inst[2],("/api/v1" if role=="api" else "")+P,
                    (API if role=="api" else HMAC) if auth else {})
            def pair(members,want):
                # One private DB, parallel independent API/service listeners.
                with cf.ThreadPoolExecutor(max_workers=4) as pool:
                    got=[future.result() for future in [pool.submit(call,m) for m in members]]
                for member, result in zip(members, got):
                    target = want
                    if member[0][4][0] == str(c) and want["openvino_error"] == "native Rust does not load the Python OpenVINO runtime":
                        target = dict(want, openvino_error="OpenVINO device query skipped because the render device is missing")
                    assert result == (200, target), got
            def count(item):
                p=item[1]/"calls"
                return len(p.read_text().splitlines()) if p.exists() else 0
            def close(members):
                for item in reversed(members):finalize(item)
                assert not cleanup_errors and not stop_uncertainty,cleanup_errors+stop_uncertainty
            absent=group("missing",dict(configured,SUBTITLE_INTEL_GPU_RENDER_DEVICE=str(root/"absent")))
            pair(absent,expected(root/"absent",missing=True))
            for m in absent:assert call(m,False)[0]==401 and count(m)==0
            close(absent)
            present=group("unconfigured",dict(env,SUBTITLE_INTEL_GPU_RENDER_DEVICE=str(node),VIDEOROLL_V2_OPENVINO_RUNTIME=str(root/"missing")))
            pair(present,expected(node))
            (slot/"vendor").write_text("0x1002")
            pair(present,expected(node,available=False))
            (slot/"vendor").write_bytes(b"\xff\xfe")
            pair(present,expected(node,available=False))
            (slot/"device").unlink();(slot/"driver").unlink()
            pair(present,expected(node,available=False,pci=None,driver=None))
            (slot/"vendor").write_text("0x8086")
            (slot/"device").write_text("")
            pair(present,expected(node,pci="",driver=None))
            node.unlink();pair(present,expected(node,missing=True));node.touch()
            (slot/"device").unlink()
            unrelated=root/"unrelated";unrelated.write_text("synthetic-private")
            (slot/"device").symlink_to(unrelated)
            for m in present[2:]:assert call(m)==(200,expected(node,pci=None,driver=None))
            (slot/"device").unlink();(slot/"device").write_text("x"*4097)
            for m in present[2:]:assert call(m)==(200,expected(node,pci=None,driver=None))
            (slot/"device").unlink();os.mkfifo(slot/"device")
            for m in present[2:]:
                begin=time.monotonic();assert call(m)==(200,expected(node,pci=None,driver=None))
                assert time.monotonic()-begin<1 and request(m[0][2],"/health",{})[0]==200
            (slot/"device").unlink();(slot/"device").write_text("0x56a5");(slot/"driver").symlink_to(driver)
            close(present)
            invalid_path=group("relative",dict(configured,VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE="relative",VIDEOROLL_C_INFERENCE="relative"))
            pair(invalid_path,expected(node,error="OpenVINO runtime device query failed"))
            assert all(count(m)==0 for m in invalid_path);close(invalid_path)
            # No actual Rust invocation on deliberately untrusted paths.
            mock.chmod(0o722)
            held=group("untrusted",configured,which=(c,))
            pair(held,expected(node,error="OpenVINO runtime device query failed"))
            assert all(count(m)==0 for m in held);close(held)
            mock.chmod(0o700)
            actual=group("configured",configured)
            for m in actual:assert call(m,False)[0]==401 and count(m)==0
            successes={"gpu":["CPU","GPU.0"],"cpu":["gpu","CPU",42,""],"mixed":[None,4,"GPU-any",{"x":True}],
                "arbitrary":{"a":2,"b":[True,None]},"null":None,"missingdevices":None,"nullresult":None}
            for mode,devices in successes.items():
                setmode(actual,mode);pair(actual,expected(node,devices=devices,error=None))
            fail=expected(node,error="OpenVINO runtime device query failed")
            for mode in ("failed","invalid","missingresult","wrongtype","deep","truncated","zero","oversize"):
                setmode(actual,mode);pair(actual,fail)
            setmode(actual,"timeout")
            started=time.monotonic()
            pair(actual,fail);assert 9<=time.monotonic()-started<13
            setmode(actual,"gpu");pair(actual,expected(node,devices=successes["gpu"],error=None))
            assert all(count(m)==17 for m in actual)
            # Pressure and disconnect use C browser only. Two jobs admitted,
            # third+ rejected; one device gate owns both permits. Health must
            # remain responsive. Timeout includes gate wait.
            browser=actual[2];setmode([browser],"slow")
            before_pressure=count(browser)
            barrier=threading.Barrier(5)
            def pending():
                barrier.wait(timeout=3);return call(browser)
            pressure_start=time.monotonic()
            with cf.ThreadPoolExecutor(max_workers=4) as pool:
                jobs=[pool.submit(pending) for _ in range(4)]
                barrier.wait(timeout=3);time.sleep(.3)
                assert request(browser[0][2],"/health",{},2)[0]==200
                got=[j.result(timeout=14) for j in jobs]
            success_pair=(200,expected(node,devices=successes["gpu"],error=None))
            assert sum(status==503 for status,_ in got)==2 and sum(result==success_pair for result in got)==2,got
            assert 3.5<=time.monotonic()-pressure_start<8 and count(browser)==before_pressure+2
            setmode([browser],"timeout");before_cancel=count(browser)
            with socket.create_connection(("127.0.0.1",browser[0][2]),timeout=2) as peer:
                header="".join(f"{k}: {v}\r\n" for k,v in API.items())
                peer.sendall(f"GET /api/v1{P} HTTP/1.1\r\nHost: localhost\r\n{header}Connection: close\r\n\r\n".encode())
                deadline=time.monotonic()+2
                while count(browser)==before_cancel and time.monotonic()<deadline:time.sleep(.02)
                assert count(browser)==before_cancel+1
            assert request(browser[0][2],"/health",{},2)[0]==200
            setmode([browser],"gpu")
            # Do not need to wait the ten-second probe timeout after client
            # closure; the next available gate must recover promptly.
            start=time.monotonic();assert call(browser)==(200,expected(node,devices=successes["gpu"],error=None))
            assert time.monotonic()-start<3
            assert count(browser)==before_cancel+2
            close(actual)
            assert full_snapshot(pg)==before
            success=True
        finally:
            # Independent cleanup attempts preserve evidence if any ownership
            # or restoration proof fails. No automatic temp-directory removal.
            for item in list(reversed(instances)):finalize(item)
            # A surviving API or C private mock group must never see the
            # real DRM tree. If absence is uncertain, leave the synthetic
            # mount in the private namespace and retain this root. Namespace
            # persists for surviving processes; no numeric signal guesses.
            if instances or stop_uncertainty:
                cleanup_errors.extend(stop_uncertainty)
                cleanup_errors.append("mount deliberately retained: process absence unproven")
            else:
                try:
                    if mount_attempted:restore_mount(fake,baseline)
                    else:assert mount_identity()==baseline
                except Exception as exc:cleanup_errors.append("mount "+type(exc).__name__)
            try:pg.close()
            except Exception as exc:cleanup_errors.append("PG "+type(exc).__name__)
            cleanup_proven=not cleanup_errors
            if not cleanup_proven:raise RuntimeError("fixture cleanup uncertain: "+str(cleanup_errors))
    finally:
        if success and cleanup_proven:
            trusted_root(root)
            assert root.parent==Path("/opt/.webcodex-worktrees") and root.name.startswith("vr-intel-device-")
            verified=root.stat(follow_symlinks=False)
            assert (verified.st_dev,verified.st_ino)==owned_identity
            shutil.rmtree(root);assert not root.exists()
            print("PASS Intel actual Rust/C browser+HMAC: missing/unconfigured, 17 configured frame cases per role, synthetic metadata safeguards, auth, timeout/pressure/health/disconnect, exact argv+Unix PG trace, unchanged rows and owned fixture cleanup",flush=True)
        else:print("RETAIN owned fixture for failure/uncertainty:",root,flush=True)

def sys_flags_unoptimized():
    import sys
    return sys.flags.optimize==0

if __name__=="__main__":main()