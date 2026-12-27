#!/usr/bin/env python3
"""Actual Rust/C gateway + original Rust SAU intake (router only, no worker).

Run only in an isolated loopback-only network namespace, with the existing
owned PostgreSQL fixture and VR_WITH_SAU_LOGIN_PROXY=ON C API binary. No
browser/noVNC, login/check Worker, real credentials or external network.
"""
from contextlib import ExitStack
from pathlib import Path
import hashlib
import http.client
from http.server import HTTPServer, BaseHTTPRequestHandler
import json
import os
import re
import shutil
import socket
import socketserver
import subprocess
import threading
import tempfile
from uuid import uuid4

import source_recovery_differential as f
import sau_direct_intake_fixture as d
import sau_login_start_differential as ledger
import sau_native_read_differential as native
import dubbing_retry_completion_differential as owned
from manual_dubbing_completion_differential import StartupOwnedPG
from knowledge_canonical_get_differential import namespace_check, PATH
import argparse

PREFIX="/api/v1/settings/publish/social/login-sessions/"
DISABLED={"detail":"conflict: native SAU browser login not explicitly enabled"}


def post(port,path,raw,token,mime="application/json"):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
    h={"Content-Type":mime} if mime else {}
    if token:h["x-videoroll-internal-token"]=token
    try:
        conn.request("POST",path,body=raw,headers=h)
        r=conn.getresponse();data=r.read(1048577);kind=r.headers.get_content_type()
        assert len(data)<=1048576 and r.getheader('Location') is None
        return r.status,kind,json.loads(data) if kind=="application/json" else data
    finally:conn.close()


class OwnedLoginRole(owned.OwnedApi):
    """Reuse B88 exact process/PID/reaper; additionally allow only the
    separately selected numeric loopback sidecar port in API traces."""
    def __init__(self,root,env,argv,port,sidecar_port=None):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        self.strace_exe=str(Path(shutil.which("strace",path=PATH)).resolve(strict=True))
        self.sidecar_port=sidecar_port
        trace=root/"trace"
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                  "-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        log=(root/"api.log").open("wb")
        try:proc=subprocess.Popen(self.cmd,env=env,stdout=log,stderr=log,start_new_session=True)
        except BaseException:log.close();raise
        self.instance=(proc,log,port,trace,argv)
        self.leader=owned.proc_stat(proc.pid)

    def trace_and_absence(self,pg):
        assert owned.identity(self.root)==self.root_id and self.absent
        _,_,_,trace,argv=self.instance
        files=list(trace.parent.glob(trace.name+".*"));assert files
        lines=[]
        for file in files:
            assert file.is_file() and not file.is_symlink()
            tid=file.name[len(trace.name)+1:]
            assert re.fullmatch(r"[1-9][0-9]*",tid) and not Path("/proc",tid).exists()
            assert file.stat().st_size<=16*1024*1024
            lines.extend(file.read_text().splitlines())
        expected='execve('+json.dumps(argv[0])+', ['+", ".join(json.dumps(a) for a in argv)+'], '
        execs=[line for line in lines if re.search(r"execve(?:at)?\(",line)]
        assert len(execs)==1 and execs[0].startswith(expected) and execs[0].endswith("= 0")
        conns=[line for line in lines if "connect(" in line]
        allowed='sa_family=AF_UNIX, sun_path='+json.dumps(str(pg.sock/".s.PGSQL.5432"))+'}'
        nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"'
        local=(f'sa_family=AF_INET, sin_port=htons({self.sidecar_port}), sin_addr=inet_addr("127.0.0.1")'
               if self.sidecar_port is not None else None)
        assert any(allowed in line for line in conns),"missing private PG connection"
        assert all(allowed in line or (nscd in line and "= -1 ENOENT" in line) or
                   (local and local in line) for line in conns),"unexpected connection"
        if local:assert any(local in line for line in conns),"expected local sidecar connection not observed"


class OwnedRoles:
    def __init__(self,root,pg,env):
        self.root=root;self.pg=pg;self.env=env;self.roles=[];self.uncertain=False

    def launch(self,env,argv,port,sidecar=None):
        assert self.pg.container and self.pg.inspect()==self.pg.container
        work=self.root/("role-"+uuid4().hex);work.mkdir()
        try:role=OwnedLoginRole(work,env,argv,port,sidecar)
        except BaseException:self.uncertain=True;raise
        self.roles.append(role)
        role.wait_ready()
        return role

    def finish(self,role):
        try:
            role.stop()
            role.trace_and_absence(self.pg)
        except BaseException:self.uncertain=True;raise
        self.roles.remove(role)

    def close(self):
        errors=[]
        for role in reversed(self.roles.copy()):
            if not role.attempted:
                try:self.finish(role)
                except BaseException as exc:errors.append(exc)
        if self.roles or self.uncertain:
            raise RuntimeError("owned login role cleanup remains unproved; retain private PG/root") from (errors[0] if errors else None)


def choose_port():
    with socket.socket() as sock:sock.bind(("127.0.0.1",0));return sock.getsockname()[1]


def sidecar_role(roles,db,marker,start=False):
    port=choose_port()
    env={**roles.env,"VR_SAU_INTAKE_FIXTURE_ROOT":str(roles.root),
         "VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker,
         "VR_SAU_INTAKE_FIXTURE_BIND":f"127.0.0.1:{port}",
         "VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK":"true","VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH":"true",
         "VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN":"true" if start else "false",
         "VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX":"false","VIDEOROLL_V2_NATIVE_OUTBOX_ONLY":"true",
         "VIDEOROLL_V2_STORAGE_ROOT":str(roles.root)}
    if start:env["VR_SAU_INTAKE_FIXTURE_LOGIN_START"]="true"
    return roles.launch(env,[str(d.RUST)],port)


def gateway_role(roles,binary,db,sidecar_port):
    port=choose_port()
    env=f.env_for(roles.root,db)
    env.update(roles.env,VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",
               VIDEOROLL_V2_SOCIAL_PUBLISHER_URL=f"http://127.0.0.1:{sidecar_port}",
               INTERNAL_API_SECRET=d.SECRET,VIDEOROLL_C_SAU_LOGIN_PROXY="true")
    return roles.launch(env,[str(binary),"api"],port,sidecar_port)


def exercise_disabled(roles,db,marker):
    # Both endpoints are actual handlers, but neither has a consumer runtime.
    with ExitStack() as stack:
        owner=sidecar_role(roles,db,marker);stack.callback(roles.finish,owner)
        port=choose_port();env=native.env(roles.root,db,f"127.0.0.1:{port}");env.update(roles.env)
        c=roles.launch(env,[str(f.C),"service","social-publisher"],port);stack.callback(roles.finish,c)
        endpoints=((owner.instance[2],d.TOKEN),(c.instance[2],native.TOKEN))
        before=ledger.snapshot()
        for raw in [b'{"account_name":"ok"}',b'["ok"]',b'{"account_name":"","ignored":1}',
                    b'{"account_name":"\\u0000"}']:
            for port,token in endpoints:
                assert post(port,"/login-sessions/invalid-platform",raw,token)==(409,"application/json",DISABLED)
        for raw,status in [(b"{}",422),(b"null",422),(b'{"account_name":1}',422),(b'["a","b"]',422),
                           (b'{"account_name":"a","account_name":"b"}',422),(b"{",400)]:
            for port,token in endpoints:assert post(port,"/login-sessions/douyin",raw,token)[:2]==(status,"text/plain")
        for port,token in endpoints:
            assert post(port,"/login-sessions/douyin",b"{}",None)[0]==401
            assert post(port,"/login-sessions/douyin",b"{}","incorrect")[0]==403
            assert post(port,"/login-sessions/douyin",b"{}",token,"text/plain")[:2]==(415,"text/plain")
        assert ledger.snapshot()==before


def exercise_gateway(roles,db,marker):
    with ExitStack() as stack:
        owner=sidecar_role(roles,db,marker,start=True);stack.callback(roles.finish,owner)
        ports=[]
        for binary in (f.RUST,f.C):
            role=gateway_role(roles,binary,db,owner.instance[2])
            stack.callback(roles.finish,role);ports.append(role.instance[2])
        baseline=ledger.snapshot()
        for raw,status in [(b"null",422),(b"{}",422),(b'[]',422),(b'{"account_name":"a","ignored":0}',422),
                           (b'{"account_name":"a","account_name":"b"}',422),(b"{",400)]:
            assert all(post(p,PREFIX+"douyin",raw,f.TOKEN)[:2]==(status,"text/plain") for p in ports)
        for platform,raw,expected in [("DOUYIN",b'{"account_name":"ok"}',"unsupported SAU platform"),
                                      ("douyin",b'{"account_name":"  "}',"invalid SAU account name"),
                                      ("douyin",b'{"account_name":"a\\u0000b"}',"invalid SAU account name")]:
            assert all(post(p,PREFIX+platform,raw,f.TOKEN)==(400,"application/json",{"detail":"invalid input: "+expected}) for p in ports)
        for p in ports:
            assert post(p,PREFIX+"douyin",b'{"account_name":"x"}',None)[0]==401
            assert post(p,PREFIX+"douyin",b'{"account_name":"x"}',f.TOKEN,"text/plain")[:2]==(415,"text/plain")
        assert ledger.snapshot()==baseline
        rows=[]
        for p in ports:
            before=ledger.snapshot();out=post(p,PREFIX+"douyin",b'["  local_fixture  "]',f.TOKEN)
            assert out[:2]==(200,"application/json"),out
            after=ledger.snapshot()
            # Global exclusivity conflict with the newly admitted pending row.
            pair=[post(other,PREFIX+"xiaohongshu",b'{"account_name":"other"}',f.TOKEN) for other in ports]
            assert pair==[(409,"application/json",{"detail":"conflict: conflict: another browser login session is already active"})]*2,pair
            assert ledger.snapshot()==after
            rows.append(ledger.check_success(before,after,(out[0],out[2]),"douyin","local_fixture",None))
        assert rows[0]==rows[1]
        assert ledger.snapshot()==baseline
        print("PASS actual local Rust admission through both gateway implementations, exact conflict and no extra row",flush=True)


def exercise_unknown(roles,db):
    """Intentionally malformed local HTTP acknowledgements are not real
    admitted sessions. Require 502/no retry/unchanged physical ledger."""
    base={"id":str(uuid4()),"platform":"douyin","account_name":"local_fixture",
          "state":"starting","message":None,"finished_at":None,
          "browser_url":"/social-login/vnc.html?path=/social-login/websockify",
          "created_at":"2026-01-02T03:04:05.123456Z"}
    replies=[
        (201,dict(base)),
        (200,{**base,"created_at":"abcdefghijklmnopqrst"}),
        (200,{**base,"created_at":"2026-02-30T03:04:05Z"}),
        (200,{**base,"created_at":"2026-01-02T03:04:05.000Z"}),
        (200,{**base,"created_at":"2026-01-02T03:04:05+08:00"}),
    ]
    observed=[];errors=[];stopping=threading.Event()
    class LocalHTTPServer(HTTPServer):
        def server_bind(self):
            # HTTPServer's default getfqdn can issue a hostname lookup.
            socketserver.TCPServer.server_bind(self)
            self.server_name="127.0.0.1";self.server_port=self.server_address[1]
    class BadReceipt(BaseHTTPRequestHandler):
        def setup(self):
            self.request.settimeout(5)
            super().setup()
        def log_message(self,*args):pass
        def do_POST(self):
            try:
                assert self.path=="/login-sessions/douyin"
                assert self.headers.get_all("x-videoroll-internal-token")==[d.TOKEN]
                lengths=self.headers.get_all("Content-Length")
                assert lengths and len(lengths)==1 and 0<int(lengths[0])<=4096
                raw=self.rfile.read(int(lengths[0]))
                assert len(raw)==int(lengths[0]) and json.loads(raw)=={"account_name":"local_fixture"}
                i=len(observed);observed.append(self.path)
                assert i<len(replies),"upstream login request replayed"
                status,dto=replies[i];payload=json.dumps(dto).encode()
                self.send_response(status);self.send_header("Content-Type","application/json")
                self.send_header("Content-Length",str(len(payload)));self.send_header("Connection","close")
                self.end_headers();self.wfile.write(payload)
            except BaseException as exc:errors.append(exc)
    with LocalHTTPServer(("127.0.0.1",0),BadReceipt) as mock:
        mock.timeout=.2
        def run():
            try:
                while not stopping.is_set():mock.handle_request()
            except BaseException as exc:errors.append(exc)
        thread=threading.Thread(target=run,name="fixture-unknown-receipts")
        thread.start();role=None
        try:
            role=gateway_role(roles,f.C,db,mock.server_port)
            before=ledger.snapshot()
            for index,_ in enumerate(replies,1):
                result=post(role.instance[2],PREFIX+"douyin",b'{"account_name":"local_fixture"}',f.TOKEN)
                assert result==(502,"application/json",{"detail":"upstream temporarily unavailable"}),result
                assert len(observed)==index and not errors
                assert ledger.snapshot()==before
        finally:
            try:
                if role:roles.finish(role)
            finally:
                stopping.set();thread.join(timeout=8)
                if thread.is_alive():
                    roles.uncertain=True
                    raise RuntimeError("owned synthetic HTTP handler did not stop")
        assert len(observed)==len(replies) and not errors
    print("PASS actual malformed local wire acknowledgements held, no retry or durable admission",flush=True)


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--fixture-netns",action="store_true",required=True)
    ap.add_argument("--parent-netns",required=True)
    ap.add_argument("--rust-api-sha256",required=True)
    ap.add_argument("--c-sha256",required=True)
    ap.add_argument("--rust-sidecar-sha256",required=True)
    a=ap.parse_args();assert __debug__;owned.identity_vectors()
    f.RUST=f.RUST.resolve(strict=True);f.C=f.C.resolve(strict=True);d.RUST=d.RUST.resolve(strict=True)
    def hashes():
        for binary,expected in ((f.RUST,a.rust_api_sha256),(f.C,a.c_sha256),(d.RUST,a.rust_sidecar_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==expected
    hashes()
    root=Path(tempfile.mkdtemp(prefix="vr-sau-intake-",dir="/tmp"))
    identity=owned.identity(root);clean=False
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    original_sql=f.sql
    try:
        assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
        namespace_check(env,a.parent_netns)
        pg=StartupOwnedPG(root,env);roles=OwnedRoles(root,pg,env)
        try:
            pg.init();f.sql=pg.sql
            marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            exercise_disabled(roles,pg.db,marker)
            exercise_gateway(roles,pg.db,marker)
            exercise_unknown(roles,pg.db)
        finally:
            f.sql=original_sql;roles.close()
            pg.close();assert pg.inspect() is None
            hashes();clean=True
    finally:
        if clean and owned.identity(root)==identity:
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_SAU_LOGIN_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD owned private login fixture retained",root,flush=True)


if __name__=="__main__":main()
