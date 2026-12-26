#!/usr/bin/env python3
"""Source-only private orchestrator SAU DELETE wire fixture.
Synthetic trusted sidecar on private loopback, no DB, no credential material,
no external network. A separate owned SAU SQL test is required for persistence.
"""
import argparse
import hashlib
import hmac
import http.client
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import tempfile
import threading
import time

from knowledge_canonical_get_differential import PATH, namespace_check
import dubbing_retry_completion_differential as owned

TOKEN=secrets.token_hex(32)
SECRET="fixture-private-delete-"+secrets.token_hex(24)
HMAC="v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
ID="38b676c6-816f-41f2-b45e-5ecc2c02f200"
ROUTE="/api/v1/settings/publish/social/accounts/"+ID

def sha(binary,expected):
    assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
    with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==expected

class Sidecar(HTTPServer):
    def __init__(self,status,body):
        self.records=[];self.errors=[];self.status=status;self.payload=body
        super().__init__(("127.0.0.1",0),Handler)
        self.timeout=5
    def get_request(self):
        sock,addr=super().get_request()
        sock.settimeout(3)
        return sock,addr
    def handle_error(self,request,address):
        self.errors.append("sidecar handler failed")

class Handler(BaseHTTPRequestHandler):
    protocol_version="HTTP/1.1"
    def log_message(self,*args):pass
    def do_DELETE(self):
        server=self.server
        record=(self.command,self.path,self.headers.get_all("x-videoroll-internal-token"),
                self.headers.get("Content-Length"),self.headers.get("Transfer-Encoding"))
        server.records.append(record)
        if record!=("DELETE","/accounts/"+ID,[HMAC],"0",None):
            self.send_error(500);return
        payload=server.payload
        self.send_response(server.status)
        self.send_header("Content-Type","application/json")
        if 300<=server.status<400:
            self.send_header("Location",f"http://127.0.0.1:{server.server_port}/never")
        self.send_header("Content-Length",str(len(payload)))
        self.send_header("Connection","close")
        self.end_headers();self.wfile.write(payload);self.close_connection=True

class ProxyRole(owned.OwnedApi):
    def __init__(self,binary,expected,root,listener,sidecar):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        self.strace_exe=str(Path(shutil.which("strace",path=PATH)).resolve(strict=True))
        sha(binary,expected)
        trace=root/"trace";argv=[str(binary),"--listener-fd",str(listener.fileno())]
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                  "-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C",
             "VIDEOROLL_C_SAU_DELETE_PROXY":"true","VIDEOROLL_V2_INTERNAL_TOKEN":TOKEN,
             "INTERNAL_API_SECRET":SECRET,"VIDEOROLL_V2_SOCIAL_PUBLISHER_URL":f"http://127.0.0.1:{sidecar.server_port}"}
        log=(root/"proxy.log").open("wb")
        try:
            proc=subprocess.Popen(self.cmd,pass_fds=(listener.fileno(),),env=env,cwd=root,
                stdin=subprocess.DEVNULL,stdout=log,stderr=log,start_new_session=True)
        except BaseException:
            log.close();raise
        self.instance=(proc,log,0,trace,argv)
        self.leader=owned.proc_stat(proc.pid)
    def require_live(self):
        assert owned.await_exact_identity(self.identity_probe,30,lambda:time.sleep(.05)) is True
        assert self.identity_probe() is True
    def finish(self,sidecar,forwarded):
        self.stop();assert self.absent
        assert owned.identity(self.root)==self.root_id
        trace=self.instance[3];argv=self.instance[4]
        files=sorted(trace.parent.glob(trace.name+".*"));assert files
        lines=[]
        for path in files:
            assert path.is_file() and not path.is_symlink()
            tid=path.name[len(trace.name)+1:]
            assert re.fullmatch(r"[1-9][0-9]*",tid) and not Path("/proc",tid).exists()
            lines.extend(path.read_text().splitlines())
        execs=[line for line in lines if re.search(r"execve(?:at)?\(",line)]
        expected='execve('+json.dumps(argv[0])+', ['+", ".join(json.dumps(v) for v in argv)+'], '
        assert len(execs)==1 and execs[0].startswith(expected) and execs[0].endswith("= 0")
        connections=[line for line in lines if "connect(" in line]
        allowed=f'sa_family=AF_INET, sin_port=htons({sidecar.server_port}), sin_addr=inet_addr("127.0.0.1")'
        nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"}'
        assert sum(allowed in line for line in connections)==(1 if forwarded else 0)
        assert all(allowed in line or (nscd in line and "= -1 ENOENT" in line) for line in connections)

def case(root,binary,expected,*,path=ROUTE,auth=TOKEN,extra="",up_status=200,up_body=b'{"ok":true}',
         forwarded=True,wanted=200,detail=None):
    # Never let uncertain process ownership authorize deletion of the root.
    sidecar=Sidecar(up_status,up_body)
    thread=threading.Thread(target=sidecar.serve_forever,kwargs={"poll_interval":.05})
    thread.start()
    try:
        with socket.socket(socket.AF_INET,socket.SOCK_STREAM) as listener:
            listener.bind(("127.0.0.1",0));listener.listen(1);listener.setblocking(False)
            address=listener.getsockname()
            work=Path(tempfile.mkdtemp(prefix="role-",dir=root))
            role=ProxyRole(binary,expected,work,listener,sidecar)
        try:
            role.require_live()
            with socket.create_connection(address,timeout=10) as client:
                wire=f"DELETE {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                if auth is not None:wire+="x-videoroll-v2-internal-token: "+auth+"\r\n"
                wire+=extra+"\r\n"
                client.sendall(wire.encode())
                response=http.client.HTTPResponse(client)
                try:
                    response.begin();data=response.read(262145)
                    assert len(data)<=262144 and SECRET.encode() not in data and HMAC.encode() not in data
                    result=response.status,json.loads(data)
                finally:response.close()
            assert result[0]==wanted
            if detail is not None:assert result[1]=={"detail":detail}
            if wanted==200:assert result[1]=={"ok":True}
            if forwarded:assert role.instance[0].wait(timeout=5)==0
        finally:
            role.finish(sidecar,forwarded)
        assert not sidecar.errors
        assert len(sidecar.records)==(1 if forwarded else 0)
    finally:
        sidecar.shutdown();thread.join(timeout=5);sidecar.server_close()
        assert not thread.is_alive()

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--binary",type=Path,required=True)
    parser.add_argument("--binary-sha256",required=True)
    parser.add_argument("--fixture-netns",action="store_true",required=True)
    parser.add_argument("--parent-netns",required=True)
    args=parser.parse_args();assert __debug__
    binary=args.binary.resolve(strict=True);sha(binary,args.binary_sha256)
    root=Path(tempfile.mkdtemp(prefix="vr-sau-delete-proxy-",dir="/tmp"));identity=owned.identity(root)
    clean=False
    try:
        env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
        namespace_check(env,args.parent_netns)
        case(root,binary,args.binary_sha256)
        case(root,binary,args.binary_sha256,auth=None,extra="Authorization: Bearer "+TOKEN+"\r\n")
        case(root,binary,args.binary_sha256,auth=None,forwarded=False,wanted=401)
        case(root,binary,args.binary_sha256,auth="",extra="Authorization: Bearer "+TOKEN+"\r\n",forwarded=False,wanted=401)
        case(root,binary,args.binary_sha256,extra="Cookie: fixture=1\r\n",forwarded=False,wanted=501)
        case(root,binary,args.binary_sha256,path=ROUTE+"?q=1",forwarded=False,wanted=404)
        case(root,binary,args.binary_sha256,path=ROUTE.replace(ID,"%33"+ID[1:]),forwarded=False,wanted=404)
        case(root,binary,args.binary_sha256,up_status=404,up_body=b'{"detail":"resource not found: social account not found"}',wanted=404,detail="resource not found: resource not found: social account not found")
        case(root,binary,args.binary_sha256,up_status=409,up_body=b'{"detail":"conflict: account is busy; wait for browser login"}',wanted=409,detail="conflict: conflict: account is busy; wait for browser login")
        case(root,binary,args.binary_sha256,up_status=403,up_body=b'{"detail":"invalid internal service credentials"}',wanted=401)
        for status,body in ((201,b'{"ok":true}'),(200,b'{"ok":false}'),(200,b'{"ok":true,"extra":1}'),
                            (200,b'{"ok":false,"ok":true}'),(200,b'not-json'),
                            (302,b'{"ok":true}'),(500,b'{"detail":"synthetic-sensitive-marker"}')):
            case(root,binary,args.binary_sha256,up_status=status,up_body=body,wanted=502,detail="upstream temporarily unavailable")
        sha(binary,args.binary_sha256);clean=True
    finally:
        if clean and owned.identity(root)==identity:
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_SAU_DELETE_PROXY_FIXTURE_CLEAN_AND_TRACED")
        else:print("HOLD private SAU DELETE proxy fixture retained",root,flush=True)

if __name__=="__main__":
    main()
