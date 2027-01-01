#!/usr/bin/env python3
"""Actual C egress listener filesystem socket qualification, no DB/network.

Only generated paths under /run/vr-c-uds-actual-* and numeric fixture
identities are used. No host accounts, listeners or config are changed.
Malformed egress fetch is rejected before execution; all traffic is local AF_UNIX. Backend runs
in its own empty net namespace (including no direct TCP listener).
"""
import errno
import hashlib
import hmac
import json
import os
from pathlib import Path
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

ROOT=Path(__file__).resolve().parents[3]
C=Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).resolve()
ROLE_UID,ROLE_GID=65531,65531
GATE_UID,GATE_GID=65532,65532
WORKER_UID,WORKER_GID=65533,65533
SECRET="isolated-uds-egress-fixture-only-secret"
TOKEN="v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()

def ids(uid,gid,groups=None):
    group_arg="--clear-groups" if groups is None else "--groups="+",".join(map(str,groups))
    return ["setpriv",f"--reuid={uid}",f"--regid={gid}",group_arg]

def env(root,path,extras=None):
    return dict({"PATH":os.environ["PATH"],"HOME":str(root),"INTERNAL_API_SECRET":SECRET,
                 "VIDEOROLL_V2_HTTP_SOCKET":str(path)},**(extras or {}))

def command(uid=ROLE_UID,gid=ROLE_GID):
    # unshare execs the dropped child; it has no veth or outside routes.
    return ["unshare","--net",*ids(uid,gid),str(C),"service","egress-gateway"]

def role_parent(root,name):
    p=root/name
    p.mkdir();os.chown(p,ROLE_UID,ROLE_GID);p.chmod(0o750)
    return p

def invalid(root,path,extras=None,uid=ROLE_UID,gid=ROLE_GID):
    result=subprocess.run(command(uid,gid),env=env(root,path,extras),
                          capture_output=True,timeout=6)
    assert result.returncode in (1,2),(str(path),result.returncode,result.stderr[-512:])
    assert b"filesystem" in result.stderr or b"exclusive" in result.stderr,(str(path),result.stderr[-512:])

# Only the child uses the literal localhost Host header; never TCP/DNS.
CLIENT=r"""
import errno,json,socket,sys
s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);s.settimeout(4)
try:s.connect(sys.argv[1])
except PermissionError:sys.exit(13)
s.sendall(bytes.fromhex(sys.argv[2]))
result=b''
while True:
    data=s.recv(65536)
    if not data:break
    result+=data
print(result.hex())
"""
def request(path,method="GET",target="/health",token=None,
            uid=GATE_UID,gid=GATE_GID,groups=(ROLE_GID,)):
    text=f"{method} {target} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
    body=b"{}" if method=="POST" else b""
    if body:text+=f"Content-Length: {len(body)}\r\nContent-Type: application/json\r\n"
    if token is not None:text+="x-videoroll-internal-token: "+token+"\r\n"
    raw=(text+"\r\n").encode()+body
    result=subprocess.run([*ids(uid,gid,groups),sys.executable,"-c",CLIENT,str(path),raw.hex()],
                          capture_output=True,timeout=6)
    if result.returncode==13:return 13,None
    assert result.returncode==0,(result.returncode,result.stderr[-512:])
    payload=bytes.fromhex(result.stdout.decode().strip())
    headers,body=payload.split(b"\r\n\r\n",1)
    status=int(headers.split(b" ",2)[1])
    return status,json.loads(body) if body else None

def no_tcp(child):
    # Inspect only this exact private namespace, not any live host role.
    proc_id=str(child.pid)
    assert subprocess.check_output(["nsenter","--target",proc_id,"--net","--","ss","-H","-ltn"]).strip()==b""
    links=subprocess.check_output(["nsenter","--target",proc_id,"--net","--","ip","-o","link","show"],text=True)
    assert len(links.splitlines())==1 and ": lo:" in links,links

def start(root,path):
    proc=subprocess.Popen(command(),env=env(root,path),stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        for _ in range(120):
            if proc.poll() is not None:
                raise AssertionError(("actual egress start failed",proc.returncode,proc.stderr.read()[-1024:]))
            if path.is_socket():
                st=path.stat()
                if stat.S_IMODE(st.st_mode)==0o660 and stat.S_IMODE(path.parent.stat().st_mode)==0o750:return proc
            time.sleep(.05)
        raise AssertionError("actual egress did not publish verified socket")
    except BaseException:
        if proc.poll() is None:proc.kill()
        proc.wait(timeout=5)
        proc.stdout.close();proc.stderr.close()
        raise

def stop(proc,kill=False):
    if proc.poll() is None:
        proc.kill() if kill else proc.terminate()
    out,err=proc.communicate(timeout=10)
    assert proc.returncode==(-9 if kill else 0),(proc.returncode,err[-1024:])

STARTUP_CLIENT=r"""
import errno,os,socket,stat,sys,time
path=sys.argv[1];allowed=sys.argv[2]=="gate"
end=time.monotonic()+3;seen_private=0;attempts=0
print("ready",flush=True)
while time.monotonic()<end:
    if stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode)==0o700:seen_private+=1
    s=socket.socket(socket.AF_UNIX);s.settimeout(.1);attempts+=1
    try:s.connect(path)
    except OSError as e:
        assert e.errno in (errno.ENOENT,errno.EACCES,errno.ECONNREFUSED,errno.EAGAIN),(e.errno,e)
    else:
        assert allowed,"unauthorized identity connected during startup"
        st=os.stat(path)
        assert stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode)==0o750
        assert stat.S_ISSOCK(st.st_mode) and (st.st_uid,st.st_gid,stat.S_IMODE(st.st_mode))==(65531,65531,0o660)
        print("connected only after published owner/group mode",seen_private,attempts,flush=True)
        sys.exit(0)
    finally:s.close()
    time.sleep(.0003)
assert not allowed,"gate did not reach the ready listener"
print("unauthorized startup attempts denied",seen_private,attempts,flush=True)
"""
def startup_observer(path,gate):
    identity=ids(GATE_UID,GATE_GID,(ROLE_GID,)) if gate else ids(WORKER_UID,WORKER_GID)
    proc=subprocess.Popen([*identity,sys.executable,"-c",STARTUP_CLIENT,str(path),"gate" if gate else "worker"],
                          stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    assert proc.stdout.readline().strip()=="ready"
    return proc

def startup_observed(proc):
    try:
        out,err=proc.communicate(timeout=5)
        assert proc.returncode==0,(proc.returncode,err)
        print(out.strip(),flush=True)
    finally:
        if proc.poll() is None:proc.kill();proc.wait(timeout=2)

def gate_cannot_replace(path):
    code="""import os,sys
try:os.unlink(sys.argv[1])
except PermissionError:sys.exit(13)
sys.exit(1)
"""
    result=subprocess.run([*ids(GATE_UID,GATE_GID,(ROLE_GID,)),sys.executable,"-c",code,str(path)],
                          capture_output=True,timeout=6)
    assert result.returncode==13,(result.returncode,result.stderr)

def acl_blob():
    # Linux UAPI posix_acl_xattr: version2, owner, extra named user,
    # group, mask, other. A real inherited ACL could otherwise widen
    # socket mode0660 to the named identity.
    entries=[(1,7,0xffffffff),(2,5,WORKER_UID),(4,5,0xffffffff),
             (16,5,0xffffffff),(32,0,0xffffffff)]
    return struct.pack("<I",2)+b"".join(struct.pack("<HHI",*x) for x in entries)

def main():
    assert os.geteuid()==0,"requires root only for isolated child identities/netns"
    assert C.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-c-uds-actual-",dir="/run") as tmp:
        root=Path(tmp);root.chmod(0o755)
        parent=role_parent(root,"role")
        leaf=parent/"egress.sock"
        parent_mode=lambda p:stat.S_IMODE(p.stat().st_mode)
        # Lexical invalids and conflicting explicit TCP bind. No actual
        # bind or DB access may be attempted after rejecting these.
        for value in ("","@abstract","relative.sock",str(parent)+"/../egress.sock",
                      str(parent)+"//egress.sock",str(parent)+"/./egress.sock",
                      str(parent)+"/.sock",str(parent)+"/bad name.sock",
                      str(parent)+"/"+("a"*110)+".sock",str(parent/"not-a-socket")):
            invalid(root,value)
        invalid(root,leaf,{"VIDEOROLL_V2_EGRESS_BIND":"127.0.0.1:8020"})
        invalid(root,leaf,{"VIDEOROLL_V2_EGRESS_BIND":""})
        invalid(root,leaf,{"VIDEOROLL_V2_EGRESS_BIND":"0.0.0.0:8020",
                           "VIDEOROLL_V2_EGRESS_ALLOW_CONTAINER_BIND":"true"})
        invalid(root,leaf,uid=0,gid=0)
        # API config-check performs lexical admission only and cannot
        # open a DB; preserve existing default TCP config without opt-in.
        api_env={"PATH":os.environ["PATH"],"DATABASE_URL":"postgresql://unused@127.0.0.1:1/unused",
                 "VIDEOROLL_V2_STORAGE_ROOT":str(root),"VIDEOROLL_V2_INTERNAL_TOKEN":"x"*32}
        def config(extra):
            return subprocess.run([str(C),"config-check"],env=dict(api_env,**extra),capture_output=True,timeout=6)
        a=config({});assert a.returncode==0 and b"bind=127.0.0.1:18080" in a.stdout
        a=config({"VIDEOROLL_V2_HTTP_SOCKET":str(leaf)});assert a.returncode==0 and b"exclusive filesystem socket" in a.stdout
        a=config({"VIDEOROLL_V2_HTTP_SOCKET":str(leaf),"VIDEOROLL_V2_BIND":"127.0.0.1:18080"})
        assert a.returncode==2
        # SAU rejects conflicting bind and the still-unported legacy browser
        # outbox before DB access. Native CHECK/LOGIN/PUBLISH are admission flags.
        sau_cmd=["unshare","--net",*ids(ROLE_UID,ROLE_GID),str(C),"service","social-publisher"]
        for extra,detail in (({"VIDEOROLL_V2_SAU_BIND":"127.0.0.1:18087"},b"filesystem"),
                             ({"VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX":"true"},b"browser outbox")):
            result=subprocess.run(sau_cmd,env=env(root,leaf,dict(extra,DATABASE_URL="postgresql://unused@127.0.0.1:1/unused")),
                                  capture_output=True,timeout=6)
            assert result.returncode==2 and detail in result.stderr,(result.returncode,result.stderr)
        # Parent ownership, permissions, ancestors, stale filesystem
        # entries and ACLs must refuse without changing those entries.
        invalid(root,root/"missing"/"egress.sock")
        wrong=root/"wrong";wrong.mkdir(mode=0o750);invalid(root,wrong/"egress.sock")
        os.chown(parent,ROLE_UID,GATE_GID);invalid(root,leaf);os.chown(parent,ROLE_UID,ROLE_GID)
        parent.chmod(0o770);invalid(root,leaf);parent.chmod(0o750)
        parent.chmod(0o755);invalid(root,leaf);parent.chmod(0o750)
        sub=root/"weak";sub.mkdir(mode=0o777);sub.chmod(0o777)
        nested=role_parent(sub,"nested");invalid(root,nested/"egress.sock")
        alias=root/"alias";alias.symlink_to(parent,target_is_directory=True);invalid(root,alias/"egress.sock")
        leaf.symlink_to(root/"missing-target");invalid(root,leaf);assert leaf.is_symlink();leaf.unlink()
        leaf.write_text("sentinel");invalid(root,leaf);assert leaf.read_text()=="sentinel";leaf.unlink()
        other=parent/"unrelated";other.write_text("sentinel")
        invalid(root,leaf);assert other.read_text()=="sentinel";other.unlink()
        with socket.socket(socket.AF_UNIX) as stale:stale.bind(str(leaf))
        st=leaf.lstat();invalid(root,leaf);assert leaf.lstat().st_ino==st.st_ino;leaf.unlink()
        for attr in ("system.posix_acl_default","system.posix_acl_access"):
            try:os.setxattr(parent,attr,acl_blob())
            except OSError as e:
                assert e.errno in (errno.EOPNOTSUPP,),e
                print("SKIP POSIX ACL fixture: filesystem does not support ACL",attr,flush=True)
            else:
                assert parent_mode(parent)==0o750
                invalid(root,leaf)
                os.removexattr(parent,attr)
                parent.chmod(0o750)
        observers=[];proc=None
        try:
            observers.append(startup_observer(leaf,True))
            observers.append(startup_observer(leaf,False))
            proc=start(root,leaf)
            for observer in observers:startup_observed(observer)
            no_tcp(proc)
            st=leaf.lstat()
            assert stat.S_ISSOCK(st.st_mode) and (st.st_uid,st.st_gid,stat.S_IMODE(st.st_mode))==(ROLE_UID,ROLE_GID,0o660)
            assert request(leaf)==(200,{"status":"ok"})
            assert request(leaf,target="/health?x=1")== (200,{"status":"ok"})
            assert request(leaf,uid=WORKER_UID,gid=WORKER_GID,groups=None)==(13,None)
            assert request(leaf,groups=None)==(13,None)
            gate_cannot_replace(leaf)
            # Same backend directory cannot be used by a second cooperating
            # instance (even a different socket basename).
            invalid(root,parent/"second.sock")
            invalid(root,leaf)
            assert leaf.lstat().st_ino==st.st_ino
            assert request(leaf,method="POST",target="/fetch")== (401,{"detail":"internal service credentials required"})
            assert request(leaf,method="POST",target="/fetch",token="v1.wrong")== (403,{"detail":"invalid internal service credentials"})
            malformed=request(leaf,method="POST",target="/fetch",token=TOKEN)
            assert malformed[0]==400,malformed
            # UDS access control is NOT a raw-path admission policy;
            # trusted gate UID itself can still reach a normalized alias.
            assert request(leaf,target="/he%61lth")== (200,{"status":"ok"})
        finally:
            for observer in observers:
                if observer.poll() is None:observer.kill();observer.wait(timeout=2)
            if proc is not None:stop(proc)
        assert not leaf.exists(),"normal shutdown left verified socket behind"
        # Abrupt kill must not unlink another process or silently remove a
        # pre-existing stale path. Operator/isolated fixture cleans it.
        proc=start(root,leaf);stop(proc,kill=True)
        st=leaf.lstat();invalid(root,leaf);assert leaf.lstat().st_ino==st.st_ino
        leaf.unlink()
        print("PASS actual exclusive C egress UDS; owner/group0660, no TCP, unauthorized worker denied, auth/validation400, raw alias remains, startup/ACL/stale/lock/shutdown",flush=True)

if __name__=="__main__":main()
