#!/usr/bin/env python3
"""Filesystem Unix socket permission capability; no production listener.
Compile only a disposable fixture with installed LWS. Root is needed only
to set child effective IDs and create a private net namespace, no user or
group account changes. This does not prove a raw admission gate.
"""
import grp,os,pwd,socket,stat,subprocess,sys,tempfile,time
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
            def call(uid,gid):
                return subprocess.run(["setpriv",f"--reuid={uid}",f"--regid={gid}","--clear-groups",sys.executable,"-c",code,str(path)],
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
        finally:
            (root/"stop").touch()
            try:assert child.wait(timeout=6)==0
            except subprocess.TimeoutExpired:child.terminate();child.wait();raise
        print("PASS installed LWS filesystem UDS mode0660 daemon:nogroup, no TCP listener in private netns, allowed distinct gate group across namespace, denied other and same UID wrong group, default namespace refusal")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),sys.argv[4])
    else:main()
