#!/usr/bin/env python3
"""Private raw SAU DELETE differential. Synthetic full-schema socket-only PG;
no real credential, browser, production service or external network."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import tempfile
import time
from uuid import uuid4

import sau_account_disable_differential as typed
import sau_direct_intake_fixture as d
import source_recovery_differential as f
from bilibili_p2_admission_differential import init


def stop(proc):
    if proc.poll() is None:
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=3)
    proc.stdout.close()


def raw_case(driver, env, path, token=d.TOKEN, *, method="DELETE", extra=b"", suffix=b"", admitted=False):
    proc = subprocess.Popen([str(driver)], env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        assert select.select([proc.stdout], [], [], 10)[0], "fixture listener not ready"
        port = int(proc.stdout.readline())
        assert 1 <= port <= 65535
        wire = f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n".encode()
        if token is not None:
            wire += b"x-videoroll-internal-token: " + token.encode() + b"\r\n"
        wire += extra + b"\r\n" + suffix
        with socket.create_connection(("127.0.0.1", port), timeout=20) as peer:
            peer.sendall(wire)
            parts = []
            try:
                while True:
                    v = peer.recv(4096)
                    if not v:
                        break
                    parts.append(v)
            except ConnectionResetError:
                pass
        data = b"".join(parts)
        if admitted:
            assert proc.wait(timeout=5) == 0, "entered but did not deliver known result"
        if not data:
            return None, None
        head, body = data.split(b"\r\n\r\n", 1)
        status = int(head.splitlines()[0].split()[1])
        assert b"connection: close" in head.lower()
        assert typed.SECRET.encode() not in body
        return status, json.loads(body)
    finally:
        stop(proc)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture-netns", required=True, action="store_true")
    parser.parse_args()
    assert len(f.sh("ip", "-o", "link", "show").splitlines()) == 1 and not f.sh("ip", "route", "show")
    d.RUST = Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"]).resolve(strict=True)
    driver = Path(os.environ["VIDEOROLL_SAU_DISABLE_H1_FIXTURE"]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root = Path(tmp)
        rust = None
        try:
            db = init(root)
            marker = uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);"
                  f"INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            rust = d.launch(root, db, marker)
            env = {"PATH": os.environ["PATH"], "VR_SAU_INTAKE_FIXTURE_ROOT": str(root),
                   "VR_SAU_INTAKE_FIXTURE_DATABASE_URL": db, "VR_SAU_INTAKE_FIXTURE_MARKER": marker}

            def c(id, **kwargs):
                return raw_case(driver, env, "/accounts/" + id, **kwargs)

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
                result = raw_case(driver, env, path, **kw)
                assert result[0] == status, (path, kw, result)
                assert typed.snapshot(id) == before
            # Valid explicit CL=0 exercises parser's bodyless framing.
            assert c(id, extra=b"Content-Length: 0\r\n", admitted=True) == typed.OK
            assert typed.snapshot(id) == typed.expected(before, typed.OK)
            # A concurrent Rust-style account lock must serialize with a
            # submitting state change before the private C busy read.
            id, _ = typed.account()
            jid = typed.job(id, "douyin", "queued")
            lock = subprocess.Popen(["docker", "exec", "-i", f.CONTAINER, "psql",
                                     "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1"],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    text=True, start_new_session=True)
            try:
                lock.stdin.write(f"BEGIN; SELECT id FROM accounts WHERE id='{id}' FOR UPDATE;"
                                 f"UPDATE publish_jobs SET state='submitting' WHERE id='{jid}';"
                                 "SELECT 'LOCKED';\n")
                lock.stdin.flush()
                assert lock.stdout.readline().strip() == id and lock.stdout.readline().strip() == "LOCKED"
                with ThreadPoolExecutor(max_workers=1) as executor:
                    future = executor.submit(c, id, admitted=True)
                    try:
                        deadline = time.monotonic() + 2.0
                        while time.monotonic() < deadline:
                            n = f.sql("SELECT count(*) FROM pg_stat_activity WHERE "
                                      "application_name='videoroll-c-sau-disable-private' "
                                      "AND wait_event_type='Lock' AND query LIKE 'SELECT platform%FOR UPDATE'")
                            if n == "1":
                                break
                            time.sleep(0.05)
                        else:
                            raise AssertionError("private account lock wait not observed")
                        assert not future.done()
                        lock.stdin.write("COMMIT;\n\\q\n")
                        lock.stdin.flush()
                        assert lock.wait(timeout=3) == 0
                        assert future.result(timeout=20) == typed.BUSY
                        assert typed.snapshot(id)["account"][0]["is_active"] is True
                    finally:
                        if lock.poll() is None:
                            lock.stdin.write("ROLLBACK;\n\\q\n")
                            lock.stdin.flush()
            finally:
                if lock.poll() is None:
                    try:
                        lock.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        os.killpg(lock.pid, signal.SIGKILL)
                        lock.wait(timeout=3)
                lock.stdin.close()
                lock.stdout.close()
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
            if rust:
                d.stop(rust)
                d.trace(rust[3], root, d.RUST)
            if f.created:
                subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True,
                               stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
