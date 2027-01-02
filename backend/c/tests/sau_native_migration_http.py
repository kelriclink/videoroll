#!/usr/bin/env python3
"""C-only SAU migration regression: disposable PG18, synthetic state, fake CLI.

Run as root (only to drop the isolated native worker to a numeric UID):
  python3 backend/c/tests/sau_native_migration_http.py --binary /build/videoroll-c
No production DB/env is inherited; PostgreSQL has --network=none. No real SAU,
browser, credentials, external HTTP or login/publish executor is started.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
import hmac
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import tempfile
import time
from urllib.parse import quote
from uuid import uuid4

ROOT = Path(__file__).resolve().parents[3]
SECRET = "synthetic-sau-migration-" + secrets.token_hex(16)
TOKEN = secrets.token_hex(32)
HMAC = "v1." + hmac.new(SECRET.encode(), b"videoroll-internal-service:v1", hashlib.sha256).hexdigest()
STATE = b'{"cookies":[],"origins":[]}'
SAU_UID = 65530
PREFIX = "/api/v1/settings/publish/social"


def literal(value):
    return "'" + str(value).replace("'", "''") + "'"


class Database:
    def __init__(self, root):
        self.name = "vr-sau-native-migration-" + secrets.token_hex(8)
        self.ident = None
        self.sock = root / "pg"
        self.sock.mkdir(mode=0o777)
        self.sock.chmod(0o777)
        self.dsn = "postgresql://postgres@localhost/postgres?host=" + quote(str(self.sock), safe="")

    def __enter__(self):
        try:
            self.ident = subprocess.check_output([
                "docker", "run", "-d", "--pull=never", "--network=none", "--name", self.name,
                "--label", "videoroll.fixture=sau-native-migration", "-v", str(self.sock) + ":/var/run/postgresql",
                "-e", "POSTGRES_HOST_AUTH_METHOD=trust", "pgvector/pgvector:pg18"], text=True).strip()
            for _ in range(120):
                # The image's temporary init server has Unix sockets but no
                # TCP listener; wait for the final server before migrations.
                ready = subprocess.run(["docker", "exec", self.ident, "pg_isready", "-h", "127.0.0.1", "-U", "postgres"],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if ready.returncode == 0 and (self.sock / ".s.PGSQL.5432").is_socket():
                    break
                time.sleep(.1)
            else:
                raise RuntimeError("private PG18 did not become ready")
            for path in [ROOT / "backend/c/tests/bootstrap_legacy_for_integration.sql",
                         *sorted((ROOT / "migrations/sql").glob("*.sql"))]:
                result = subprocess.run(["docker", "exec", "-i", self.ident, "psql", "-U", "postgres",
                                         "-q", "-v", "ON_ERROR_STOP=1"], input=path.read_bytes(), capture_output=True)
                assert result.returncode == 0, (path.name, result.stderr[-2000:])
            return self
        except BaseException:
            self.close()
            raise

    def sql(self, text):
        return subprocess.check_output(["docker", "exec", self.ident, "psql", "-U", "postgres",
                                        "-Atq", "-v", "ON_ERROR_STOP=1", "-c", text], text=True).strip()

    def close(self):
        if self.ident:
            observed = subprocess.check_output(["docker", "inspect", "--format", "{{.Id}}", self.name], text=True).strip()
            assert observed == self.ident, "refuse cleanup of a replaced fixture container"
            subprocess.run(["docker", "rm", "-f", "-v", self.ident], check=True, stdout=subprocess.DEVNULL)
            self.ident = None

    def __exit__(self, *args):
        self.close()


def choose_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def call(port, path, method="GET", *, native=False, auth=True, body=None, mime="application/json"):
    headers = {"Content-Type": mime}
    if auth:
        headers["x-videoroll-internal-token" if native else "x-videoroll-v2-internal-token"] = HMAC if native else TOKEN
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request(method, path, body=body, headers=headers)
        result = conn.getresponse()
        raw = result.read()
        assert STATE not in raw and SECRET.encode() not in raw
        return result.status, json.loads(raw) if result.headers.get_content_type() == "application/json" and raw else raw
    finally:
        conn.close()


class Role:
    def __init__(self, binary, root, db, name, *, native=False, extra=None):
        self.root = root
        self.port = choose_port()
        self.env = {"PATH": os.environ["PATH"], "HOME": str(root), "DATABASE_URL": db.dsn,
                    "INTERNAL_API_SECRET": SECRET, "VIDEOROLL_V2_STORAGE_ROOT": str(root),
                    "VIDEOROLL_V2_INTERNAL_TOKEN": TOKEN, "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI": "false"}
        self.env["VIDEOROLL_V2_SAU_BIND" if native else "VIDEOROLL_V2_BIND"] = f"127.0.0.1:{self.port}"
        self.env.update(extra or {})
        self.log = (root / (name + ".log")).open("wb")
        args = [str(binary), "service", "social-publisher"] if native else [str(binary), "api"]
        self.proc = subprocess.Popen(args, env=self.env, stdout=self.log, stderr=self.log)
        try:
            for _ in range(120):
                assert self.proc.poll() is None, (name, (root / (name + ".log")).read_text()[-2000:])
                try:
                    if call(self.port, "/health")[0] == 200:
                        break
                except OSError:
                    pass
                time.sleep(.05)
            else:
                raise RuntimeError("role did not become ready: " + name)
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
            raise
        finally:
            self.log.close()


def multipart(name="fixture-import", state=STATE):
    boundary = "sau-native-migration-boundary"
    data = (f'--{boundary}\r\nContent-Disposition: form-data; name="account_name"\r\n\r\n{name}\r\n'
            f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="fixture.json"\r\n'
            'Content-Type: application/json\r\n\r\n').encode() + state + f'\r\n--{boundary}--\r\n'.encode()
    return data, "multipart/form-data; boundary=" + boundary


def admission(binary, root, db, stack):
    flags = {"VIDEOROLL_V2_SAU_ENABLE_NATIVE_" + mode: "true" for mode in ("CHECK", "LOGIN", "PUBLISH")}
    native = Role(binary, root, db, "native", native=True, extra=dict(flags, VIDEOROLL_C_SAU_NATIVE_IMPORT="true"))
    stack.callback(native.close)
    gateway = Role(binary, root, db, "gateway", extra={
        "VIDEOROLL_V2_SOCIAL_PUBLISHER_URL": f"http://127.0.0.1:{native.port}",
        "VIDEOROLL_C_SAU_IMPORT_PROXY": "true", "VIDEOROLL_C_SAU_LOGIN_PROXY": "true"})
    stack.callback(gateway.close)
    disabled = Role(binary, root, db, "disabled-gateway", extra={
        "VIDEOROLL_V2_SOCIAL_PUBLISHER_URL": f"http://127.0.0.1:{native.port}"})
    stack.callback(disabled.close)
    raw, mime = multipart()
    path = PREFIX + "/accounts/douyin"
    assert call(disabled.port, path, "POST", body=raw, mime=mime)[0] == 501
    assert call(gateway.port, path, "POST", auth=False, body=raw, mime=mime)[0] == 401
    imported = call(gateway.port, path, "POST", body=raw, mime=mime)
    assert imported[0] == 200, imported
    aid = imported[1]["account"]["id"]
    op = imported[1]["check_job_id"]
    with ThreadPoolExecutor(max_workers=2) as pool:
        repeated = list(pool.map(lambda _: call(gateway.port, path, "POST", body=raw, mime=mime), range(2)))
    assert repeated == [imported, imported], repeated
    bad, mime = multipart("invalid/name")
    assert call(gateway.port, path, "POST", body=bad, mime=mime)[0] == 400
    checked = call(gateway.port, PREFIX + f"/accounts/{aid}/check", "POST")
    assert checked == imported, checked
    assert call(gateway.port, PREFIX + "/accounts/bad/check", "POST")[0] == 400
    assert call(gateway.port, PREFIX + f"/accounts/{aid}/check", "POST", auth=False)[0] == 401
    assert db.sql("SELECT count(*) FROM operation_inbox WHERE runtime_engine='rust-sau-check'") == "1"
    print("PASS import: opt-in 501 -> 200, two C HTTP hops, concurrent dedup, malformed/auth refusals", flush=True)
    print("PASS check proxy: default compiled, C API -> native pending receipt with exactly one operation", flush=True)

    # Keep generated executables outside /run, which may be mounted noexec.
    runtime = binary.parent / "checker"
    runtime.mkdir(mode=0o700)
    os.chown(runtime, SAU_UID, SAU_UID)
    cookies = runtime / "cookies"
    cookies.mkdir(mode=0o700)
    os.chown(cookies, SAU_UID, SAU_UID)
    executable = runtime / "fake-sau"
    executable.write_text('#!/bin/sh\ntest "$*" = "douyin check --account fixture-import" || exit 2\n'
                          'test -f cookies/douyin_fixture-import.json || exit 3\nprintf called > invoked\n')
    executable.chmod(0o700)
    os.chown(executable, SAU_UID, SAU_UID)
    env = dict(native.env, SAU_RUNTIME_DIR=str(runtime), SAU_COOKIES_DIR=str(cookies),
               SAU_EXECUTABLE=str(executable), HOME=str(runtime),
               VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN="false", VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="false")
    trace = runtime / "worker.trace"
    result = subprocess.run(["strace", "-ff", "-qq", "-s", "256", "-e", "trace=connect,execve,execveat",
                             "-o", str(trace), str(binary), "sau-native-tick"], env=env, user=SAU_UID, group=SAU_UID,
                            extra_groups=[], capture_output=True, timeout=15)
    if result.returncode:
        diagnostic = db.sql("SELECT runtime_engine,status,attempt_count,last_error FROM operation_inbox ORDER BY created_at")
        logs = subprocess.run(["docker", "logs", db.ident], capture_output=True)
        traces = "\n".join(path.read_text() for path in runtime.glob("worker.trace.*"))
        raise AssertionError((result.stderr, diagnostic, (runtime / "invoked").exists(), logs.stderr[-4000:], traces))
    assert (runtime / "invoked").read_text() == "called"
    assert not (cookies / "douyin_fixture-import.json").exists()
    assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{op}'") == "completed"
    assert db.sql(f"SELECT check_state FROM accounts WHERE id='{aid}'") == "valid"
    traces = "\n".join(path.read_text() for path in runtime.glob("worker.trace.*"))
    connections = [line for line in traces.splitlines() if "connect(" in line]
    assert connections and all(str(db.sock / ".s.PGSQL.5432") in line or
                               ('sun_path="/var/run/nscd/socket"' in line and "ENOENT" in line)
                               for line in connections), connections
    print("PASS native CHECK: real C worker + fake SAU CLI, valid settlement and private cookie cleanup", flush=True)

    expired_account, expired_op = str(uuid4()), str(uuid4())
    db.sql(f"INSERT INTO accounts(id,platform,name,is_active,check_state) "
           f"VALUES('{expired_account}','douyin','fixture-expired',true,'checking');"
           f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,lease_owner,lease_until) "
           f"VALUES('{expired_op}','fixture-expired:{expired_op}','rust-sau-check','processing',"
           f"'{{\"account_id\":\"{expired_account}\"}}','c-sau-check',now()-interval '1 second')")
    recovered = subprocess.run([str(binary), "sau-native-tick"], env=env, user=SAU_UID, group=SAU_UID,
                               extra_groups=[], capture_output=True, timeout=8)
    assert recovered.returncode == 0, recovered.stderr
    assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{expired_op}'") == "completed"
    assert db.sql(f"SELECT check_state FROM accounts WHERE id='{expired_account}'") == "error"
    print("PASS native CHECK recovery: shared actor settles expired legacy-owner checks without CLI replay", flush=True)

    login = call(gateway.port, PREFIX + "/login-sessions/douyin", "POST", body=b'{"account_name":"fixture-login"}')
    assert login[0] == 200 and login[1]["state"] == "starting", login
    sid = login[1]["id"]
    assert call(native.port, "/login-sessions/douyin", "POST", native=True,
                body=b'{"account_name":"other"}')[0] == 409
    assert call(native.port, "/login-sessions/" + sid, "DELETE", native=True, auth=False)[0] == 401
    canceled = call(native.port, "/login-sessions/" + sid, "DELETE", native=True)
    assert canceled[0] == 200 and canceled[1]["state"] == "canceled", canceled
    assert call(gateway.port, PREFIX + "/login-sessions/" + sid, "DELETE") == canceled
    assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{sid}'") == "completed"
    assert call(native.port, "/login-sessions/" + str(uuid4()), "DELETE", native=True)[0] == 404
    processing = str(uuid4())
    db.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,lease_owner,lease_until) "
           f"VALUES('{processing}','fixture-login:{processing}','rust-sau-login','processing',"
           "'{\"platform\":\"douyin\",\"account_name\":\"fixture-running\"}',"
           "'{\"state\":\"running\"}','fixture-browser-owner',now()+interval '5 minutes')")
    canceling = call(native.port, "/login-sessions/" + processing, "DELETE", native=True)
    assert canceling[0] == 200 and canceling[1]["state"] == "canceling", canceling
    assert db.sql(f"SELECT status||':'||lease_owner FROM operation_inbox WHERE id='{processing}'") == "processing:fixture-browser-owner"
    db.sql(f"UPDATE operation_inbox SET status='completed' WHERE id='{processing}'")
    print("PASS native LOGIN admission + automatic cancel gate: 200 starting -> 200 canceled; conflict/auth/404", flush=True)

    task, account = str(uuid4()), str(uuid4())
    key = f"v2/render/{task}/fixture.mp4"
    db.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) "
           f"VALUES('{account}','xiaohongshu','fixture-publish','dbplain:v1:{{\"cookies\":[],\"origins\":[]}}',true,'valid');"
           f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{task}','local','own','rendered','rust');"
           f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{task}','video_final','{key}')")
    payload = {"platform": "xiaohongshu", "task_id": task, "account_id": account,
               "video": {"type": "storage", "key": key}, "cover": None, "batch_id": None,
               "meta": {"title": "Synthetic migration fixture", "desc": "No actual publication", "tags": ["fixture"]},
               "platform_options": {}, "force_retry": False}
    raw = json.dumps(payload).encode()
    published = call(native.port, "/sau/xiaohongshu/publish", "POST", native=True, body=raw)
    assert published[0] == 200, published
    assert call(native.port, "/sau/xiaohongshu/publish", "POST", native=True, body=raw) == published
    job = published[1]["job_id"]
    assert db.sql(f"SELECT count(*) FROM operation_inbox WHERE request_json->>'job_id'='{job}' AND runtime_engine='rust-sau-publish' AND status='pending'") == "1"
    assert db.sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "1"
    assert db.sql(f"SELECT count(*) FROM outbox_events WHERE aggregate_id IN(SELECT id::text FROM publish_jobs WHERE task_id='{task}')") == "1"
    print("PASS native PUBLISH admission: 200 + replay, exactly one publish/inbox/outbox; executor intentionally not started", flush=True)
    target = PREFIX + "/accounts/" + aid
    native_target = "/accounts/" + aid
    before = db.sql(f"SELECT row_to_json(a) FROM accounts a WHERE id='{aid}'")
    assert call(gateway.port, target, "DELETE", auth=False)[0] == 401
    assert call(native.port, native_target, "DELETE", native=True, auth=False)[0] == 401
    assert call(gateway.port, PREFIX + "/accounts/bogus", "DELETE")[0] == 400
    assert call(native.port, "/accounts/bogus", "DELETE", native=True)[0] == 400
    assert db.sql(f"SELECT row_to_json(a) FROM accounts a WHERE id='{aid}'") == before
    deleted = call(gateway.port, target, "DELETE")
    assert deleted == (200, {"ok": True}), deleted
    assert db.sql(f"SELECT is_active::text||':'||(secrets_encrypted='')::text FROM accounts WHERE id='{aid}'") == "false:true"
    assert call(native.port, native_target, "DELETE", native=True) == deleted
    assert call(gateway.port, PREFIX + "/accounts/" + str(uuid4()), "DELETE")[0] == 404
    assert call(native.port, "/accounts/" + str(uuid4()), "DELETE", native=True)[0] == 404
    print("PASS DELETE: authenticated API TCP -> SAU TCP disables account and clears credentials; replay/auth/invalid/404", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    args = parser.parse_args()
    assert os.geteuid() == 0, "root only for isolated native worker UID fixture"
    binary = args.binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-sau-native-", dir="/run") as directory, \
            tempfile.TemporaryDirectory(prefix="vr-sau-exec-", dir="/tmp") as executable_directory:
        root = Path(directory)
        root.chmod(0o755)
        # Worktrees/build roots can intentionally be mode0700. Do not relax
        # those permissions just to run the isolated nonroot child fixtures.
        executable_root = Path(executable_directory)
        executable_root.chmod(0o755)
        executable = executable_root / "videoroll-c"
        shutil.copyfile(binary, executable)
        executable.chmod(0o755)
        with Database(root) as db, ExitStack() as stack:
            admission(executable, root, db, stack)
    print("PASS C-only SAU migration suite (synthetic credentials; no real login or publish)", flush=True)


if __name__ == "__main__":
    main()
