#!/usr/bin/env python3
"""Private raw SAU DELETE differential. Synthetic full-schema socket-only PG;
no real credential, browser, production service or external network."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import select
import shutil
import socket
import subprocess
import tempfile
import time
from uuid import uuid4

import sau_account_disable_differential as typed
import sau_direct_intake_fixture as d
import source_recovery_differential as f
import dubbing_retry_completion_differential as owned
from manual_dubbing_completion_differential import StartupOwnedPG
from knowledge_canonical_get_differential import PATH, namespace_check


class OwnedRole(owned.OwnedApi):
    """B88 process identity/reaper, adapted for the port-printing C driver,
    unmodified Rust role, and exact Docker interactive SQL lock holder."""
    def __init__(self,root,env,argv,*,port=0,pipe=False,interactive=False):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        self.traced=not interactive
        trace=root/"trace"
        if self.traced:
            self.strace_exe=str(Path(shutil.which("strace",path=PATH)).resolve(strict=True))
            self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                      "-o",str(trace),*argv]
        else:
            self.strace_exe=str(Path(argv[0]).resolve(strict=True))
            self.cmd=[self.strace_exe,*argv[1:]]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        log=None if pipe else (root/"api.log").open("wb")
        try:
            proc=subprocess.Popen(self.cmd,env=env,stdout=subprocess.PIPE if pipe else log,
                  stderr=subprocess.DEVNULL if pipe else log,
                  stdin=subprocess.PIPE if interactive else subprocess.DEVNULL,start_new_session=True)
        except BaseException:
            if log:log.close()
            raise
        self.instance=(proc,proc.stdout if pipe else log,port,trace,argv)
        self.leader=owned.proc_stat(proc.pid)

    def require_live(self):
        assert owned.await_exact_identity(self.identity_probe,30,lambda:time.sleep(.05)) is True
        assert self.identity_probe() is True

    def read_line(self,cap,seconds):
        self.require_live()
        proc=self.instance[0]
        raw=b"";deadline=time.monotonic()+seconds
        while not raw.endswith(b"\n"):
            assert len(raw)<cap and time.monotonic()<deadline
            assert select.select([proc.stdout],[],[],max(0,deadline-time.monotonic()))[0]
            byte=os.read(proc.stdout.fileno(),1)
            assert byte
            raw+=byte
        return raw

    def read_port(self):
        raw=self.read_line(7,12)
        assert re.fullmatch(rb"[1-9][0-9]{0,4}\n",raw)
        port=int(raw);assert 1<=port<=65535
        self.require_live()
        return port

    def finish(self,pg):
        proc=self.instance[0]
        if proc.stdin is not None and not proc.stdin.closed:proc.stdin.close()
        self.stop()
        assert self.absent
        if self.traced:
            self.trace(pg)
            trace=self.instance[3]
            files=list(trace.parent.glob(trace.name+".*"));assert files
            for file in files:
                assert file.is_file() and not file.is_symlink()
                tid=file.name[len(trace.name)+1:]
                assert re.fullmatch(r"[1-9][0-9]*",tid)
                assert not Path("/proc",tid).exists(),"owned trace PID/TID absence unproved"


class RoleOwner:
    def __init__(self,root,pg):
        self.root=root;self.pg=pg;self.uncertain=False
        self.roles=[]

    def launch(self,env,argv,**kw):
        # Failed startup after a possible spawn cannot authorize removal of
        # the private database/root by path alone.
        assert self.pg.container and self.pg.inspect()==self.pg.container
        path=self.root/("role-"+uuid4().hex);path.mkdir()
        try:
            role=OwnedRole(path,env,argv,**kw)
        except BaseException:
            self.uncertain=True;raise
        self.roles.append(role)
        return role

    def finish(self,role):
        try:role.finish(self.pg)
        except BaseException:
            self.uncertain=True;raise
        self.roles.remove(role)

    def close(self):
        errors=[]
        for role in list(reversed(self.roles)):
            if not role.attempted:
                try:self.finish(role)
                except BaseException as exc:errors.append(exc)
        if self.roles or self.uncertain:
            raise RuntimeError("owned role cleanup remains unproved; retain PG/root") from (errors[0] if errors else None)


def raw_case(owner,driver,env,path,token=d.TOKEN,*,method="DELETE",extra=b"",suffix=b"",
             admitted=False,expected_exit=None):
    role=owner.launch(env,[str(driver)],pipe=True)
    proc=role.instance[0]
    try:
        port=role.read_port()
        wire=f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n".encode()
        if token is not None:
            wire+=b"x-videoroll-internal-token: "+token.encode()+b"\r\n"
        wire+=extra+b"\r\n"+suffix
        with socket.create_connection(("127.0.0.1",port),timeout=20) as peer:
            peer.sendall(wire);data=bytearray();deadline=time.monotonic()+20
            try:
                while True:
                    peer.settimeout(max(.001,deadline-time.monotonic()))
                    v=peer.recv(min(4096,65537-len(data)))
                    if not v:break
                    data.extend(v);assert len(data)<=65536 and time.monotonic()<deadline
            except ConnectionResetError:
                pass
        if admitted:assert proc.wait(timeout=5)==0,"entered but did not deliver known result"
        if expected_exit is not None:assert proc.wait(timeout=5)==expected_exit
        if not data:return None,None
        head,body=bytes(data).split(b"\r\n\r\n",1)
        status=int(head.splitlines()[0].split()[1])
        assert b"connection: close" in head.lower() and typed.SECRET.encode() not in body
        length=[line for line in head.splitlines()[1:] if line.lower().startswith(b"content-length:")]
        assert len(length)==1 and int(length[0].split(b":",1)[1])==len(body)
        return status,json.loads(body)
    finally:owner.finish(role)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",required=True,action="store_true")
    parser.add_argument("--parent-netns",required=True)
    parser.add_argument("--rust-sha256",required=True)
    parser.add_argument("--c-sha256",required=True)
    args=parser.parse_args();assert __debug__;owned.identity_vectors()
    d.RUST=Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"]).resolve(strict=True)
    driver=Path(os.environ["VIDEOROLL_SAU_DISABLE_H1_FIXTURE"]).resolve(strict=True)
    def hashes():
        for binary,expected in ((d.RUST,args.rust_sha256),(driver,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==expected
    hashes()
    root=Path(tempfile.mkdtemp(prefix="vr-sau-intake-",dir="/tmp"))
    identity=owned.identity(root)
    clean=False
    base_env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    try:
        assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
        namespace_check(base_env,args.parent_netns)
        pg=StartupOwnedPG(root,base_env)
        owner=RoleOwner(root,pg)
        try:
            pg.init();f.sql=pg.sql
            marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);"
                  f"INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            env={**base_env,"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),
                 "VR_SAU_INTAKE_FIXTURE_DATABASE_URL":pg.db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
            with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
            rust_env={**env,"VR_SAU_INTAKE_FIXTURE_BIND":f"127.0.0.1:{port}",
                "VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK":"true","VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH":"true",
                "VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN":"false","VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX":"false",
                "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY":"true","VIDEOROLL_V2_STORAGE_ROOT":str(root)}
            rust_owner=owner.launch(rust_env,[str(d.RUST)],port=port)
            rust_owner.wait_ready()
            rust=rust_owner.instance

            def c(id,**kwargs):
                return raw_case(owner,driver,env,"/accounts/"+id,**kwargs)

            id,_=typed.account()
            unchanged=typed.snapshot(id)
            wrong_marker={**env,"VR_SAU_INTAKE_FIXTURE_MARKER":uuid4().hex}
            assert raw_case(owner,driver,wrong_marker,"/accounts/"+id,expected_exit=3)==(None,None)
            assert typed.snapshot(id)==unchanged

            # Missing / account platform / active and replay / busy priority.
            missing = str(uuid4())
            assert c(missing, admitted=True) == typed.request(rust[2], missing) == typed.MISSING
            for platform, state, active, publish, login, expected in (
                ("bilibili", "valid", True, None, None, typed.MISSING),
                ("douyin", "valid", True, "queued", None, typed.OK),
                ("xiaohongshu", "valid", False, "published", None, typed.OK),
                ("kuaishou", "checking", True, None, None, typed.BUSY),
                ("douyin", "valid", True, "submitting", None, typed.BUSY),
                ("xiaohongshu", "checking", True, "submitting", "pending", typed.LOGIN),
                ("kuaishou", "valid", True, None, "processing", typed.LOGIN),
            ):
                replies = []
                for implementation in ("rust", "c"):
                    id, name = typed.account(platform, state, active)
                    if publish:
                        typed.job(id, platform, publish)
                    if login:
                        typed.login(platform, name, login)
                    before = typed.snapshot(id)
                    res = typed.request(rust[2], id) if implementation == "rust" else c(id, admitted=True)
                    assert res == expected, (implementation, platform, res, expected)
                    assert typed.snapshot(id) == typed.expected(before, expected)
                    if expected == typed.OK:
                        after = typed.snapshot(id)
                        replay = typed.request(rust[2], id) if implementation == "rust" else c(id, admitted=True)
                        assert replay == expected and typed.snapshot(id) == after
                    replies.append(res)
                assert replies[0] == replies[1]
            # No auth, wrong token, duplicate headers, normalizer aliases,
            # nonzero body, and an already-buffered second request.
            id, _ = typed.account()
            before = typed.snapshot(id)
            assert c(id, token=None) == (401, {"detail": "internal service credentials required"})
            assert c(id, token="wrong") == (403, {"detail": "invalid internal service credentials"})
            rejects = [
                ("/%61ccounts/" + id, {}, 404),
                ("/bogus/../accounts/" + id, {}, 404),
                ("/accounts/" + id + "?x=1", {}, 404),
                ("/accounts/" + id, {"method": "POST"}, 404),
                ("/accounts/" + id.upper(), {}, 400),
                ("/accounts/" + id, {"extra": b"x-videoroll-internal-token: " + d.TOKEN.encode() + b"\r\n"}, 400),
                ("/accounts/" + id, {"extra": b"Content-Length: 0\r\nContent-Length: 0\r\n"}, 400),
                ("/accounts/" + id, {"extra": b"Content-Length: 1\r\n", "suffix": b"x"}, 400),
                ("/accounts/" + id, {"extra": b"Transfer-Encoding: chunked\r\n", "suffix": b"0\r\n\r\n"}, 400),
                ("/accounts/" + id, {"suffix": b"GET /health HTTP/1.1\r\nHost: local\r\n\r\n"}, None),
            ]
            for path, kw, status in rejects:
                result = raw_case(owner, driver, env, path, **kw)
                assert result[0] == status, (path, kw, result)
                assert typed.snapshot(id) == before
            # Valid explicit CL=0 exercises parser's bodyless framing.
            assert c(id, extra=b"Content-Length: 0\r\n", admitted=True) == typed.OK
            assert typed.snapshot(id) == typed.expected(before, typed.OK)
            # A concurrent Rust-style account lock must serialize with a
            # submitting state change before the private C busy read.
            id, _ = typed.account()
            jid = typed.job(id, "douyin", "queued")
            assert pg.container and pg.inspect()==pg.container
            docker=Path(shutil.which("docker",path=PATH)).resolve(strict=True)
            lock_argv=[str(docker),*pg.docker("exec","-i",pg.container,"psql","-U","postgres",
                                             "-Atq","-v","ON_ERROR_STOP=1")[1:]]
            lock_owner=owner.launch(base_env,lock_argv,pipe=True,interactive=True)
            lock=lock_owner.instance[0]
            lock_owner.require_live()
            try:
                lock.stdin.write((f"BEGIN; SELECT id FROM accounts WHERE id='{id}' FOR UPDATE;"
                                 f"UPDATE publish_jobs SET state='submitting' WHERE id='{jid}';"
                                 "SELECT 'LOCKED';\n").encode())
                lock.stdin.flush()
                assert lock_owner.read_line(64,5).strip()==id.encode()
                assert lock_owner.read_line(64,5).strip()==b"LOCKED"
                with ThreadPoolExecutor(max_workers=1) as executor:
                    future = executor.submit(c, id, admitted=True)
                    try:
                        deadline = time.monotonic() + 10.0
                        while time.monotonic() < deadline:
                            assert not future.done(),"private request completed before observing lock"
                            n = f.sql("SELECT count(*) FROM pg_stat_activity WHERE "
                                      "application_name='videoroll-c-sau-disable-private' "
                                      "AND wait_event_type='Lock' AND query LIKE 'SELECT platform%FOR UPDATE'")
                            if n == "1":
                                break
                            time.sleep(0.05)
                        else:
                            raise AssertionError("private account lock wait not observed")
                        assert not future.done()
                        lock_owner.require_live()
                        lock.stdin.write(b"COMMIT;\n\\q\n")
                        lock.stdin.flush()
                        assert lock.wait(timeout=3) == 0
                        assert future.result(timeout=20) == typed.BUSY
                        assert typed.snapshot(id)["account"][0]["is_active"] is True
                    finally:
                        if lock.returncode is None:
                            lock_owner.require_live()
                            lock.stdin.write(b"ROLLBACK;\n\\q\n")
                            lock.stdin.flush()
            finally:
                owner.finish(lock_owner)
            # Reject immediately or at COMMIT, never acknowledge success or replay.
            f.sql("CREATE FUNCTION fixture_h1_disable_fail() RETURNS trigger LANGUAGE plpgsql AS $$"
                  "BEGIN RAISE EXCEPTION 'fixture disable rollback'; END;$$")
            for deferred in (False, True):
                timing = "CONSTRAINT TRIGGER fixture_h1_disable_fail AFTER UPDATE" if deferred else "TRIGGER fixture_h1_disable_fail BEFORE UPDATE"
                clause = " DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON accounts{clause} FOR EACH ROW EXECUTE FUNCTION fixture_h1_disable_fail()")
                try:
                    id, _ = typed.account()
                    before = typed.snapshot(id)
                    assert c(id)[0] is None
                    assert typed.snapshot(id) == before
                finally:
                    f.sql("DROP TRIGGER fixture_h1_disable_fail ON accounts")
            print("PASS standalone raw SAU DELETE, Rust DTO/state, auth, aliases, framing, replay and rollback")
        finally:
            owner.close()
            pg.close();assert pg.inspect() is None
            hashes();clean=True
    finally:
        if clean and owned.identity(root)==identity:
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_SAU_DISABLE_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD owned private fixture retained",root,flush=True)


if __name__ == "__main__":
    main()
