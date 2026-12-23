#!/usr/bin/env python3
"""Standalone egress health and startup fence. No DB, external fetch or live bind.
POST /fetch is intentionally unmigrated; test only credential rejection, malformed
input on Rust and explicit 501 on C, never submit a valid fetch URL.
"""
import hashlib,hmac,json,os,socket,subprocess,tempfile,time,sys
from pathlib import Path
from urllib.request import Request,urlopen
from urllib.error import HTTPError,URLError
from http.client import RemoteDisconnected
import source_recovery_differential as f

RUST=f.RUST.parent/"videoroll-egress"
SECRET="  disposable-egress-health-fixture-secret  "
TOKEN="v1."+hmac.new(SECRET.strip().encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
AUTH={"X-Videoroll-Internal-Token":TOKEN}

def env(root,bind,**extra):
    return dict({"PATH":os.environ["PATH"],"HOME":str(root),"VIDEOROLL_V2_EGRESS_BIND":bind,
                 "INTERNAL_API_SECRET":SECRET},**extra)
def command(binary):
    return [str(binary)] if binary==RUST else [str(binary),"service","egress-gateway"]
def port(family=socket.AF_INET):
    with socket.socket(family,socket.SOCK_STREAM) as sock:
        sock.bind(("::1" if family==socket.AF_INET6 else "127.0.0.1",0))
        result=sock.getsockname()[1]
        assert result not in (18080,8020)
        return result
def request(base,path,method="GET",headers=None,data=None):
    try:
        r=urlopen(Request(base+path,method=method,headers=headers or {},data=data),timeout=4)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        mime=r.headers.get("Content-Type")
        return r.status,mime,json.loads(raw) if mime=="application/json" and raw else raw

def launch(binary,root,bind,**extra):
    logfile=(root/f"{binary.name}.log").open("wb")
    proc=subprocess.Popen(command(binary),env=env(root,bind,**extra),stdout=logfile,stderr=logfile)
    base="http://"+bind.replace("0.0.0.0:","127.0.0.1:")
    try:
        for _ in range(60):
            assert proc.poll() is None,(binary,(root/f"{binary.name}.log").read_text()[-1500:])
            try:
                if request(base,"/health")[0]==200:return proc,logfile,base
            except (OSError,URLError):pass
            time.sleep(.05)
        raise AssertionError("standalone egress health did not start")
    except BaseException:
        stop((proc,logfile,base));raise
def stop(instance):
    p,log,_=instance
    if p.poll() is None:p.terminate()
    try:p.wait(timeout=5)
    except subprocess.TimeoutExpired:p.kill();p.wait(timeout=3)
    log.close()

def bad(binary,root,variables):
    # A malformed/forbidden bind must exit without creating any socket.
    settings=env(root,variables.pop("bind"),**variables)
    proc=subprocess.Popen(command(binary),env=settings,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        out,err=proc.communicate(timeout=3)
        assert proc.returncode!=0,(binary,variables,out,err)
    finally:
        if proc.poll() is None:proc.kill();proc.wait(timeout=2)

def main():
    with tempfile.TemporaryDirectory(prefix="vr-egress-health-") as directory:
        root=Path(directory)
        for binary in (RUST,f.C):
            for extra in (
                {"INTERNAL_API_SECRET":""},
                {"INTERNAL_API_SECRET":"  ChAnGe-Me  "},
                {"INTERNAL_API_SECRET":"videoroll-development-internal-secret"},
                {"bind":"0.0.0.0:"+str(port())},
                {"bind":"not-a-socket-address"},
                {"bind":"0.0.0.0:"+str(port()),"VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND":"TRUE"},
            ):
                bad(binary,root,dict({"bind":"127.0.0.1:"+str(port())},**extra))
        # Keep the C cross-role stronger >=16 byte HMAC secret policy.
        bad(f.C,root,{"bind":"127.0.0.1:"+str(port()),"INTERNAL_API_SECRET":"short"})
        for family in (socket.AF_INET,socket.AF_INET6):
            instances=[]
            try:
                for binary in (RUST,f.C):
                    p=port(family);bind=("127.0.0.1:" if family==socket.AF_INET else "[::1]:")+str(p)
                    instances.append(launch(binary,root,bind))
                for proc,log,base in instances:
                    assert request(base,"/health")==request(base,"/health?x=1")==(
                        200,"application/json",{"status":"ok"})
                    assert request(base,"/health","HEAD")== (200,"application/json",b"")
                    # Must not expose API routes or a generic downloader.
                    for path in ("/ready","/api/v1/health","/api/v1/tasks","/accounts"):
                        assert request(base,path,headers=AUTH)==(404,None,b"")
                    for method,path in (("GET","/fetch"),("POST","/health")):
                        assert request(base,path,method=method,headers=AUTH)==(405,None,b"")
                    assert request(base,"/fetch","POST",data=b"not-json")==(
                        401,"application/json",{"detail":"internal service credentials required"})
                    assert request(base,"/fetch","POST",{"X-Videoroll-Internal-Token":"wrong"},b"not-json")==(
                        403,"application/json",{"detail":"invalid internal service credentials"})
                    assert request(base,"/fetch","POST",{"X-Videoroll-Internal-Token":""},b"not-json")==(
                        403,"application/json",{"detail":"invalid internal service credentials"})
                # Authentication is checked before reading request body.
                # Send only headers promising a large body, not any payload.
                for instance in instances:
                    base=instance[2];address=base.removeprefix("http://")
                    host,port_text=address.rsplit(":",1)
                    with socket.create_connection((host.strip("[]"),int(port_text)),timeout=3) as peer:
                        peer.sendall((f"POST /fetch HTTP/1.1\r\nHost: {address}\r\nContent-Length: 900000\r\nConnection: close\r\n\r\n").encode())
                        assert b" 401 " in peer.recv(1024).split(b"\r\n",1)[0]
                assert request(instances[0][2],"/fetch","POST",AUTH,b"not-json")[0]==422
                assert request(instances[1][2],"/fetch","POST",AUTH,b"not-json")==(
                    501,"application/json",{"detail":"C egress fetch is not migrated yet"})
                assert request(instances[1][2],"/health")[0]==200
                print("PASS DB-free egress health, loopback "+("IPv4" if family==socket.AF_INET else "IPv6")+
                      ", HMAC guards, no administrator routes or fetch transport",flush=True)
            finally:
                for i in reversed(instances):stop(i)
        print("PASS egress rejects development secret / invalid bind / nonloopback without exact opt-in; stronger C short-secret rejection",flush=True)
        # Only use 0.0.0.0 inside a verified new user+network namespace with
        # no external interfaces. Never bind a nonloopback host listener.
        parent_ns=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net","/bin/sh","-c",
                        'set -eu; test "$(readlink /proc/self/ns/net)" != "$1"; ip link set lo up; exec "$2" "$3" --isolated-container-bind',
                        "sh",parent_ns,sys.executable,str(Path(__file__).resolve())],
                       env=dict(os.environ,PYTHONDONTWRITEBYTECODE="1"),check=True,timeout=30)

def isolated_container_bind():
    assert {name for _,name in socket.if_nameindex()}=={"lo"}
    with tempfile.TemporaryDirectory(prefix="vr-egress-container-bind-") as directory:
        for binary in (RUST,f.C):
            instance=launch(binary,Path(directory),"0.0.0.0:"+str(port()),VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND="true")
            try:assert request(instance[2],"/health")== (200,"application/json",{"status":"ok"})
            finally:stop(instance)
    print("PASS explicit container bind flag only in fresh isolated network namespace",flush=True)

if __name__=="__main__":
    if sys.argv[1:]==["--isolated-container-bind"]:isolated_container_bind()
    else:main()
