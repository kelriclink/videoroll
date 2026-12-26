#!/usr/bin/env python3
"""Source-only qualification fixture for the private raw SAU import listener.
Fresh isolated PG container, synthetic credentials only, no browser worker,
no provider/network except inherited loopback TCP and private PG Unix socket.
Never invoke against a user-supplied database URL.
"""
import argparse
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import secrets
import re
import shutil
import time
import socket
import subprocess
import tempfile
from urllib.parse import urlparse, parse_qs
from uuid import uuid4

from knowledge_canonical_get_differential import PATH, namespace_check
from manual_dubbing_completion_differential import StartupOwnedPG
import dubbing_retry_completion_differential as owned
from subtitle_resume_action_differential import lit

# These ownership helpers only need Python and checked Docker/strace;
# no inherited VIDEOROLL_RUST_TEST_BINARY or Rust executable is consulted.
class ImportPG(StartupOwnedPG):
    def inspect(self):
        owner=super().inspect()
        if owner is not None and self.ready and self.socket_id is not None:
            socket_id=self.socket_id
            sock=self.sock/".s.PGSQL.5432"
            info=sock.lstat()
            assert (info.st_dev,info.st_ino,info.st_mode,info.st_uid,info.st_gid)==socket_id
        return owner
    def init(self):
        self.socket_id=None
        super().init()
        info=(self.sock/".s.PGSQL.5432").lstat()
        import stat
        assert stat.S_ISSOCK(info.st_mode)
        self.socket_id=(info.st_dev,info.st_ino,info.st_mode,info.st_uid,info.st_gid)
    def close(self):
        # The server removes its socket during a positively owned docker rm.
        # Require exact socket identity up to that action; thereafter only
        # verify the exact labelled container is absent (not a recreated path).
        if self.container is not None:
            assert self.inspect()==self.container
        super().close()

class OwnedImport(owned.OwnedApi):
    def __init__(self,pg,binary,root,env,listener,expected_sha):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        self.strace_exe=str(Path(shutil.which("strace",path=PATH)).resolve(strict=True))
        assert pg.container and pg.inspect()==pg.container
        check_sha(binary,expected_sha)
        trace=root/"trace"
        argv=[str(binary),"--listener-fd",str(listener.fileno())]
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                  "-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        log=(root/"api.log").open("wb")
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
    def finish(self,pg,enabled):
        self.stop()
        assert self.absent
        assert owned.identity(self.root)==self.root_id
        trace=self.instance[3];argv=self.instance[4]
        traces=sorted(trace.parent.glob(trace.name+".*"));assert traces
        lines=[]
        for path in traces:
            assert path.is_file() and not path.is_symlink()
            tid=path.name[len(trace.name)+1:]
            assert re.fullmatch(r"[1-9][0-9]*",tid)
            assert not Path("/proc",tid).exists(),"owned trace task absence unproved"
            lines.extend(path.read_text().splitlines())
        execs=[line for line in lines if re.search(r"execve(?:at)?\(",line)]
        expected='execve('+json.dumps(argv[0])+', ['+", ".join(json.dumps(v) for v in argv)+'], '
        assert len(execs)==1 and execs[0].startswith(expected) and execs[0].endswith("= 0")
        conns=[line for line in lines if "connect(" in line]
        allowed='sa_family=AF_UNIX, sun_path='+json.dumps(str(pg.sock/".s.PGSQL.5432"))+'}'
        nscd='sa_family=AF_UNIX, sun_path="/var/run/nscd/socket"}'
        assert bool(any(allowed in line for line in conns))==enabled,"fixture DB connection proof missing"
        assert all((enabled and allowed in line) or (nscd in line and "= -1 ENOENT" in line) for line in conns)

def check_sha(binary,expected):
    assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
    with binary.open("rb") as fd:
        assert hashlib.file_digest(fd,"sha256").hexdigest()==expected

class Owner:
    def __init__(self,root,pg,binary,expected_sha,marker):
        self.root=root;self.pg=pg;self.binary=binary;self.expected_sha=expected_sha;self.marker=marker
        self.roles=[];self.uncertain=False
    def launch(self,listener,enabled,marker):
        path=self.root/("role-"+uuid4().hex);path.mkdir()
        env={"PATH":PATH,"HOME":str(path),"LC_ALL":"C","DATABASE_URL":self.pg.db,
             "INTERNAL_API_SECRET":SECRET,"VIDEOROLL_V2_SAU_BIND":"127.0.0.1:18087",
             "VR_SAU_IMPORT_FIXTURE_ROOT":str(self.root),"VR_SAU_IMPORT_FIXTURE_MARKER":marker,
             "VIDEOROLL_C_SAU_EXTERNAL_CHECKER":"true",
             "VIDEOROLL_C_SAU_EXTERNAL_IMPORT":"true" if enabled else "false"}
        try:role=OwnedImport(self.pg,self.binary,path,env,listener,self.expected_sha)
        except BaseException:
            self.uncertain=True;raise
        self.roles.append((role,enabled))
        return role
    def finish(self,role,enabled):
        try:role.finish(self.pg,enabled)
        except BaseException:
            self.uncertain=True;raise
        self.roles.remove((role,enabled))
    def close(self):
        for role,enabled in list(reversed(self.roles)):
            if not role.attempted:
                try:self.finish(role,enabled)
                except BaseException:self.uncertain=True
        if self.roles or self.uncertain:
            raise RuntimeError("owned import process cleanup remains unproved; retain PG/root")


SECRET = "synthetic-private-sau-import-" + secrets.token_hex(16)
TOKEN = "v1." + hmac.new(SECRET.encode(), b"videoroll-internal-service:v1", hashlib.sha256).hexdigest()
BOUNDARY = "fixture-boundary"

def form(name, storage, *, duplicate=False):
    first = (f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="account_name"\r\n\r\n'
             f'{name}\r\n').encode()
    file = (f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="file"; filename="fixture.json"\r\n'
            'Content-Type: application/json\r\n\r\n').encode() + storage + b"\r\n"
    return first + (first if duplicate else b"") + file + f"--{BOUNDARY}--\r\n".encode()

def request(owner, body, *, token=TOKEN, enabled=True, send_body=True, expected_exit=False,
            path="/accounts/douyin", marker=None):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0));listener.listen(1);listener.setblocking(False)
        address=listener.getsockname()
        role=owner.launch(listener,enabled,marker or owner.marker)
    try:
        role.require_live()
        with socket.create_connection(address,timeout=18) as client:
            header = (f"POST {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
                      f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
                      f"Content-Length: {len(body)}\r\n")
            if token is not None:
                header += f"x-videoroll-internal-token: {token}\r\n"
            client.sendall((header + "\r\n").encode())
            if send_body:client.sendall(body)
            response=http.client.HTTPResponse(client)
            try:
                response.begin();data=response.read(262145)
                assert len(data)<=262144 and b"dbplain:v1:" not in data
                result=response.status,json.loads(data)
            finally:response.close()
        if expected_exit:assert role.instance[0].wait(timeout=5)==0
        return result
    finally:owner.finish(role,enabled)

def snapshot(pg):
    return pg.sql("""SELECT jsonb_build_object('accounts',coalesce((SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM accounts a),'[]'),
        'operations',coalesce((SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),'[]'),
        'publishes',coalesce((SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p),'[]'),
        'tasks',coalesce((SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'[]'))::text""")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True, type=Path)
    ap.add_argument("--binary-sha256",required=True)
    ap.add_argument("--fixture-netns", required=True, action="store_true")
    ap.add_argument("--parent-netns", required=True)
    args=ap.parse_args()
    assert __debug__
    binary=args.binary.resolve(strict=True)
    check_sha(binary,args.binary_sha256)
    root=Path(tempfile.mkdtemp(prefix="vr-sau-intake-",dir="/tmp"))
    root_id=owned.identity(root);clean=False
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    marker=secrets.token_hex(16)
    pg=None
    try:
        namespace_check(env,args.parent_netns)
        pg=ImportPG(root,env)
        pg.init()
        assert parse_qs(urlparse(pg.db).query)["host"] == [str(root/"pg")]
        pg.sql("CREATE TABLE public.sau_import_fixture_marker(marker text PRIMARY KEY); INSERT INTO public.sau_import_fixture_marker VALUES("+lit(marker)+")")
        owner=Owner(root,pg,binary,args.binary_sha256,marker)
        try:
            name="fixture-"+uuid4().hex[:12]
            storage=b'{"origins":[],"cookies":[{"value":"synthetic","name":"fixture"}]}'
            body=form(name,storage)
            old=snapshot(pg)
            assert request(owner,body,token=None,send_body=False)[0]==401
            assert request(owner,body,token="wrong",send_body=False)[0]==403
            assert request(owner,body,enabled=False,send_body=False)[0]==409
            assert request(owner,form(name,storage,duplicate=True))[0]==400
            assert request(owner,form(name,b'{"cookies":null}'))[0]==400
            assert request(owner,body,marker=secrets.token_hex(16),expected_exit=True)[0]==503
            assert snapshot(pg)==old
            status,receipt=request(owner,body,expected_exit=True)
            assert status==200 and receipt["account"]["check_state"]=="queued"
            assert receipt["account"]["name"]==name and receipt["account"]["platform"]=="douyin"
            aid=receipt["account"]["id"]
            op=receipt["check_job_id"]
            assert pg.sql("SELECT count(*) FROM accounts WHERE id="+lit(aid))=="1"
            assert pg.sql("SELECT secrets_encrypted="+lit('dbplain:v1:{"cookies":[{"name":"fixture","value":"synthetic"}],"origins":[]}')+" FROM accounts WHERE id="+lit(aid))=="t"
            after=snapshot(pg)
            assert request(owner,body,expected_exit=True)==(200,receipt)
            assert snapshot(pg)==after
            status,rotated=request(owner,form(name,b'{"cookies":[],"origins":[]}'),expected_exit=True)
            assert status==200 and rotated["account"]["id"]==aid and rotated["check_job_id"]!=op
            assert pg.sql("SELECT result_json->>'status' FROM operation_inbox WHERE id="+lit(op))=="superseded"
            pg.sql("UPDATE accounts SET check_state='checking' WHERE id="+lit(aid))
            old=snapshot(pg)
            assert request(owner,body,expected_exit=True)[0]==409
            assert snapshot(pg)==old
            pg.sql("UPDATE accounts SET check_state='unchecked' WHERE id="+lit(aid))
            # Seed deterministic DB failure before durable commit; no optimistic
            # account receipt or residual operation/secret is allowed.
            pg.sql("CREATE FUNCTION fixture_fail_sau() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'fixture rollback'; END $$; CREATE TRIGGER fixture_fail_sau BEFORE UPDATE ON accounts FOR EACH ROW EXECUTE FUNCTION fixture_fail_sau()")
            try:
                old=snapshot(pg)
                assert request(owner,form(name+"new",storage),expected_exit=True)[0]==503
                assert snapshot(pg)==old
            finally:
                pg.sql("DROP TRIGGER fixture_fail_sau ON accounts; DROP FUNCTION fixture_fail_sau()")
            print("PASS private SAU raw auth, multipart, import, replay, rotate, busy and rollback",flush=True)
        finally:
            owner.close()
        # No process/trace uncertainty may authorize removal. Unlike the
        # old TemporaryDirectory, PG is retired and absent first.
        pg.close();assert pg.inspect() is None
        check_sha(binary,args.binary_sha256);clean=True
    finally:
        if clean and owned.identity(root)==root_id:
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_SAU_IMPORT_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD private SAU import fixture retained",root,flush=True)

if __name__=="__main__":
    main()
