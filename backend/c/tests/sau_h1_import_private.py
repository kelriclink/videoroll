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
import socket
import subprocess
import tempfile
from urllib.parse import urlparse, parse_qs
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init

SECRET = "synthetic-private-sau-import-" + secrets.token_hex(16)
TOKEN = "v1." + hmac.new(SECRET.encode(), b"videoroll-internal-service:v1", hashlib.sha256).hexdigest()
BOUNDARY = "fixture-boundary"

def form(name, storage, *, duplicate=False):
    first = (f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="account_name"\r\n\r\n'
             f'{name}\r\n').encode()
    file = (f'--{BOUNDARY}\r\nContent-Disposition: form-data; name="file"; filename="fixture.json"\r\n'
            'Content-Type: application/json\r\n\r\n').encode() + storage + b"\r\n"
    return first + (first if duplicate else b"") + file + f"--{BOUNDARY}--\r\n".encode()

def request(binary, root, db, body, *, token=TOKEN, enabled=True, send_body=True, expected_exit=False,
            path="/accounts/douyin"):
    # Parent supplies an exact private socket; executable never binds an
    # alternate address. Each successful/held DB attempt retires the process.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.setblocking(False)
        address = listener.getsockname()
        env = {"PATH": os.environ["PATH"], "HOME": str(root), "DATABASE_URL": db,
               "INTERNAL_API_SECRET": SECRET, "VIDEOROLL_V2_SAU_BIND":"127.0.0.1:18087",
               "VIDEOROLL_C_SAU_EXTERNAL_CHECKER":"true",
               "VIDEOROLL_C_SAU_EXTERNAL_IMPORT":"true" if enabled else "false"}
        proc = subprocess.Popen([str(binary), "--listener-fd", str(listener.fileno())],
                                pass_fds=(listener.fileno(),), env=env,
                                cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                start_new_session=True)
    try:
        with socket.create_connection(address, timeout=18) as client:
            header = (f"POST {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
                      f"Content-Type: multipart/form-data; boundary={BOUNDARY}\r\n"
                      f"Content-Length: {len(body)}\r\n")
            if token is not None:
                header += f"x-videoroll-internal-token: {token}\r\n"
            client.sendall((header + "\r\n").encode())
            if send_body:
                client.sendall(body)
            response = http.client.HTTPResponse(client)
            try:
                response.begin()
                result = response.status, json.loads(response.read())
            finally:
                response.close()
        if expected_exit:
            assert proc.wait(timeout=5) == 0
        return result
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

def snapshot():
    return f.sql("""SELECT jsonb_build_object('accounts',coalesce((SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM accounts a),'[]'),
        'operations',coalesce((SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),'[]'),
        'publishes',coalesce((SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p),'[]'),
        'tasks',coalesce((SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'[]'))::text""")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True, type=Path)
    ap.add_argument("--fixture-netns", required=True, action="store_true")
    ap.add_argument("--parent-netns", required=True)
    args=ap.parse_args()
    if os.readlink("/proc/self/ns/net") == args.parent_netns:
        raise RuntimeError("fixture requires a separate network namespace")
    binary=args.binary.resolve(strict=True)
    assert binary.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-sau-raw-fixture-") as tmp:
        root=Path(tmp)
        db=init(root)
        # Do not accept ambient or externally supplied database settings.
        assert parse_qs(urlparse(db).query)["host"] == [str(root/"pg")]
        name="fixture-"+uuid4().hex[:12]
        storage=b'{"origins":[],"cookies":[{"value":"synthetic","name":"fixture"}]}'
        body=form(name,storage)
        old=snapshot()
        assert request(binary,root,db,body,token=None,send_body=False)[0]==401
        assert request(binary,root,db,body,token="wrong",send_body=False)[0]==403
        assert request(binary,root,db,body,enabled=False,send_body=False)[0]==409
        assert request(binary,root,db,form(name,storage,duplicate=True))[0]==400
        assert request(binary,root,db,form(name,b'{"cookies":null}'))[0]==400
        assert snapshot()==old
        status,receipt=request(binary,root,db,body,expected_exit=True)
        assert status==200 and receipt["account"]["check_state"]=="queued"
        assert receipt["account"]["name"]==name and receipt["account"]["platform"]=="douyin"
        aid=receipt["account"]["id"]
        op=receipt["check_job_id"]
        assert f.sql("SELECT count(*) FROM accounts WHERE id="+f.literal(aid))=="1"
        assert f.sql("SELECT secrets_encrypted="+f.literal('dbplain:v1:{"cookies":[{"name":"fixture","value":"synthetic"}],"origins":[]}')+" FROM accounts WHERE id="+f.literal(aid))=="t"
        after=snapshot()
        assert request(binary,root,db,body,expected_exit=True)==(200,receipt)
        assert snapshot()==after
        status,rotated=request(binary,root,db,form(name,b'{"cookies":[],"origins":[]}'),expected_exit=True)
        assert status==200 and rotated["account"]["id"]==aid and rotated["check_job_id"]!=op
        assert f.sql("SELECT result_json->>'status' FROM operation_inbox WHERE id="+f.literal(op))=="superseded"
        f.sql("UPDATE accounts SET check_state='checking' WHERE id="+f.literal(aid))
        old=snapshot()
        assert request(binary,root,db,body,expected_exit=True)[0]==409
        assert snapshot()==old
        f.sql("UPDATE accounts SET check_state='unchecked' WHERE id="+f.literal(aid))
        # Seed deterministic DB failure before durable commit; no optimistic
        # account receipt or residual operation/secret is allowed.
        f.sql("CREATE FUNCTION fixture_fail_sau() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'fixture rollback'; END $$; CREATE TRIGGER fixture_fail_sau BEFORE UPDATE ON accounts FOR EACH ROW EXECUTE FUNCTION fixture_fail_sau()")
        try:
            old=snapshot()
            assert request(binary,root,db,form(name+"new",storage),expected_exit=True)[0]==503
            assert snapshot()==old
        finally:
            f.sql("DROP TRIGGER fixture_fail_sau ON accounts; DROP FUNCTION fixture_fail_sau()")
        print("PASS private SAU raw auth, multipart, import, replay, rotate, busy and rollback",flush=True)

if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
