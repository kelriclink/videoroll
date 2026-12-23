#!/usr/bin/env python3
"""Filesystem Unix socket permission capability; no production listener.
Compile only a disposable fixture with installed LWS. Root is needed only
to set child effective IDs and create a private net namespace, no user or
group account changes. This does not prove a raw admission gate.
"""
import grp,os,pwd,signal,socket,stat,subprocess,sys,tempfile,time
from pathlib import Path
SOURCE=Path(__file__).with_suffix(".c")
def inside(root,probe,parent):
    ns=os.readlink("/proc/self/ns/net");assert parent!=ns
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    with (root/"listener.log").open("wb") as log:
        p=subprocess.Popen([str(probe),"--fixture-only",parent,ns,str(root)],stdout=log,stderr=log)
        try:
            for _ in range(100):
                if (root/"listener.sock").is_socket():break
                assert p.poll() is None,(p.returncode,(root/"listener.log").read_text())
                time.sleep(.03)
            else:raise AssertionError("No socket")
            assert not subprocess.check_output(["ss","-H","-ltn"]).strip(),"unexpected TCP listener"
            (root/"ready").write_text(ns)
            while not (root/"stop").exists():
                assert p.poll() is None
                time.sleep(.02)
        finally:
            if p.poll() is None:p.terminate()
            assert p.wait(timeout=5)==0,(p.returncode,(root/"listener.log").read_text())
def relay_child(root,parent,gate_uid,worker_gid,backend_gid):
    # Separate namespace and distinct dropped gate identity. Socat is
    # only a byte-relay for ACL capability, NOT a raw admission proxy.
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    assert not subprocess.check_output(["ss","-H","-ltn"]).strip()
    gate=root/"gate"/"worker.sock";backend=root/"listener.sock"
    os.execvp("setpriv",["setpriv",f"--reuid={gate_uid}",f"--regid={worker_gid}",f"--groups={backend_gid}",
                        "socat",f"UNIX-LISTEN:{gate},fork,mode=0660",f"UNIX-CONNECT:{backend}"])
def main():
    assert os.geteuid()==0,"requires root for child credential and private network capability probe"
    daemon=pwd.getpwnam("daemon").pw_uid;group=grp.getgrnam("nogroup").gr_gid
    # Fixture client IDs are numeric child credentials only, never account changes.
    gate_uid=65534;other_uid=65533;other_gid=65533
    assert daemon not in (gate_uid,other_uid) and group!=other_gid
    with tempfile.TemporaryDirectory(prefix="vr-uds-boundary-",dir="/tmp") as td:
        root=Path(td);root.chmod(0o711);probe=root/"probe"
        flags=subprocess.check_output(["pkg-config","--cflags","--libs","libwebsockets"],text=True).split()
        sanitize=["-g","-O0","-fsanitize=address,undefined","-fno-omit-frame-pointer","-fno-pie","-no-pie"] if os.environ.get("VR_UDS_PROBE_SANITIZE")=="1" else []
        subprocess.run(["cc","-std=c17","-Wall","-Wextra","-Werror",*sanitize,str(SOURCE),*flags,"-o",str(probe)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        child=subprocess.Popen(["unshare","--net",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(probe),parent])
        try:
            for _ in range(100):
                if (root/"ready").is_file():break
                assert child.poll() is None
                time.sleep(.05)
            else:raise AssertionError("Private UDS fixture absent")
            assert (root/"ready").read_text()!=parent
            path=root/"listener.sock";st=path.stat()
            assert stat.S_ISSOCK(st.st_mode) and stat.S_IMODE(st.st_mode)==0o660 and st.st_uid==daemon and st.st_gid==group,(st.st_uid,st.st_gid,oct(st.st_mode))
            code="""import socket,sys
s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);s.settimeout(3)
try:
 s.connect(sys.argv[1])
except PermissionError:
 sys.exit(13)
s.sendall(b'GET /health HTTP/1.1\\r\\nHost: localhost\\r\\nConnection: close\\r\\n\\r\\n')
data=b''
while True:
 try:part=s.recv(65536)
 except ConnectionResetError:break
 if not part:break
 data+=part
print(data.decode())
assert b'200 OK' in data and b'synthetic-only' in data
"""
            def child_ids(uid,gid,groups=None):
                extra="--clear-groups" if groups is None else "--groups="+",".join(map(str,groups))
                return ["setpriv",f"--reuid={uid}",f"--regid={gid}",extra]
            def call(uid,gid,target=path,groups=None):
                return subprocess.run([*child_ids(uid,gid,groups),sys.executable,"-c",code,str(target)],
                                      capture_output=True,text=True,timeout=5)
            allowed=call(gate_uid,group);assert allowed.returncode==0,allowed
            denied=call(other_uid,other_gid);assert denied.returncode==13,denied
            # Same uid as allowed but a different primary group not owner:
            # socket group, not the arbitrary caller's UID, grants access.
            denied=call(gate_uid,other_gid);assert denied.returncode==13,denied
            # Directory is intentionally searchable, permission denial is
            # the socket's mode/group, not lack of directory traversal.
            assert stat.S_IMODE(root.stat().st_mode)==0o711
            assert subprocess.run([str(probe),"--fixture-only",parent,parent,str(root)],capture_output=True,timeout=3).returncode==2
            # Distinct worker-facing group and private backend-only group.
            # Gate has supplemental backend group, worker does not.
            worker_uid=65532;worker_gid=65533;outsider_uid=65531;outsider_gid=65531
            assert len({daemon,gate_uid,worker_uid,outsider_uid})==4 and group!=worker_gid
            gate_dir=root/"gate";gate_dir.mkdir(mode=0o710);os.chown(gate_dir,gate_uid,worker_gid);gate_dir.chmod(0o710)
            gate_socket=gate_dir/"worker.sock"
            with (root/"relay.log").open("wb") as log:
                relay=subprocess.Popen(["unshare","--net",sys.executable,str(Path(__file__).resolve()),"--relay",str(root),
                                        parent,str(gate_uid),str(worker_gid),str(group)],
                                       stdout=log,stderr=log,start_new_session=True)
                try:
                    for _ in range(100):
                        if gate_socket.is_socket():break
                        assert relay.poll() is None,(relay.returncode,(root/"relay.log").read_text())
                        time.sleep(.03)
                    else:raise AssertionError("worker relay missing")
                    # Inspect only this disposable relay namespace after
                    # it has bound the filesystem socket.
                    assert not subprocess.check_output(["nsenter","--target",str(relay.pid),"--net","ss","-H","-ltn"]).strip()
                    st=gate_socket.stat()
                    assert stat.S_IMODE(st.st_mode)==0o660 and st.st_uid==gate_uid and st.st_gid==worker_gid
                    assert call(gate_uid,worker_gid,path,[group]).returncode==0
                    through=call(worker_uid,worker_gid,gate_socket);assert through.returncode==0,through
                    direct=call(worker_uid,worker_gid,path);assert direct.returncode==13,direct
                    assert call(outsider_uid,outsider_gid,gate_socket).returncode==13
                    assert call(outsider_uid,outsider_gid,path).returncode==13
                    # Worker cannot replace gate endpoint; neither worker
                    # nor gate can unlink root-owned private backend entry.
                    unlink="import os,sys; os.unlink(sys.argv[1])"
                    for uid,gid,target,groups in ((worker_uid,worker_gid,gate_socket,None),
                                                  (worker_uid,worker_gid,path,None),
                                                  (gate_uid,worker_gid,path,[group])):
                        denied=subprocess.run([*child_ids(uid,gid,groups),sys.executable,"-c",unlink,str(target)],capture_output=True,text=True)
                        assert denied.returncode!=0 and "PermissionError" in denied.stderr and target.is_socket(),denied
                    assert call(worker_uid,worker_gid,gate_socket).returncode==0
                finally:
                    try:os.killpg(relay.pid,signal.SIGTERM)
                    except ProcessLookupError:pass
                    try:relay.wait(timeout=5)
                    except subprocess.TimeoutExpired:os.killpg(relay.pid,signal.SIGKILL);relay.wait();raise
            print("PASS distinct worker-facing relay group can reach synthetic health; backend direct denied, outsider denied both, endpoint replacement fenced")

        finally:
            (root/"stop").touch()
            try:assert child.wait(timeout=6)==0
            except subprocess.TimeoutExpired:child.terminate();child.wait();raise
        print("PASS installed LWS filesystem UDS mode0660 daemon:nogroup, no TCP listener in private netns, allowed distinct gate group across namespace, denied other and same UID wrong group, default namespace refusal")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),sys.argv[4])
    elif len(sys.argv)>1 and sys.argv[1]=="--relay":relay_child(Path(sys.argv[2]),sys.argv[3],int(sys.argv[4]),int(sys.argv[5]),int(sys.argv[6]))
    else:main()
