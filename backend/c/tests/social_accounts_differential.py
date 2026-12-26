#!/usr/bin/env python3
"""Actual Rust/C SAU account list, login-session lookup/cancel and off-loop tests.

Local HMAC-checked sidecar only. No real login, credentials, publisher,
external network or production database. Independently tests origin
fencing, platform filter, statuses, 256KiB and JSON validation, cancellation
and responsive health while requests wait on the fake origin.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
from http.client import RemoteDisconnected
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import source_recovery_differential as f
from http_read_contract_differential import AUTH, Response, compare, exact, json_response, request


PATH = "/api/v1/settings/publish/social/accounts"
HEALTH = "/api/v1/settings/publish/social/health"
SECRET = "  Local-sau-differential-fake-secret  "
TOKEN = "v1." + hmac.new(SECRET.encode(), b"videoroll-internal-service:v1",
                         hashlib.sha256).hexdigest()
ROWS = [{"id": "fixture", "platform": "douyin", "account_name": "模拟账户",
         "check_state": "valid", "nullable": None, "nested": [1, True]}]


class Sidecar(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.mode = (200, json.dumps(ROWS, ensure_ascii=False).encode(), 0.0)
        self.requests = []
        self.wire_requests = []
        self.lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.respond()

    def do_DELETE(self):
        self.respond()

    def respond(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        with self.server.lock:
            self.server.requests.append((self.path, self.headers.get("x-videoroll-internal-token")))
            self.server.wire_requests.append((self.command, self.path, self.headers.get("x-videoroll-internal-token"), body))
            status, payload, delay = self.server.mode
        if delay:
            time.sleep(delay)
        self.send_response(status)
        if status in (301, 302):
            self.send_header("Location", f"http://127.0.0.1:{self.server.server_port}/redirected")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *_):
        pass


def calls(sidecar):
    with sidecar.lock:
        return list(sidecar.requests)


def mode(sidecar, status, value, delay=0.0, raw=False):
    body = value if raw else json.dumps(value, ensure_ascii=False).encode("utf-8")
    with sidecar.lock:
        sidecar.mode = (status, body, delay)


def check(sidecar, ports, query, expected, requested_path=None, headers=AUTH):
    before = len(calls(sidecar))
    exact(ports, PATH + query, expected, headers)
    newer = calls(sidecar)[before:]
    if requested_path is None:
        assert not newer, (query, newer)
    else:
        assert newer == [(requested_path, TOKEN), (requested_path, TOKEN)], (query, newer)


def env_with(old, origin, secret=SECRET, work=None):
    def env(root, db):
        result = old(root, db)
        if origin is not None:
            result["VIDEOROLL_V2_SOCIAL_PUBLISHER_URL"] = origin
        if secret is not None:
            result["INTERNAL_API_SECRET"] = secret
        if work is not None:
            result["VIDEOROLL_V2_WORK_DIR"] = str(work)
        return result
    return env


def get(port, path=PATH, auth=AUTH, timeout=12):
    try:
        response = urlopen(Request(f"http://127.0.0.1:{port}" + path, headers=auth),
                           timeout=timeout)
    except HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response)


def abandoned(port, path=PATH, method="GET"):
    peer = socket.create_connection(("127.0.0.1", port), timeout=2)
    peer.sendall((f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                  f"x-videoroll-v2-internal-token: {f.TOKEN}\r\n"
                  "Connection: close\r\n\r\n").encode("ascii"))
    return peer


def wait_calls(sidecar, minimum, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if len(calls(sidecar)) >= minimum:
            return
        time.sleep(.015)
    raise AssertionError(("call count", len(calls(sidecar)), minimum))


def retry_busy(port):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        response = get(port)
        if response[0] != 503:
            return response
        time.sleep(.03)
    raise AssertionError("SAU worker never available")


SESSION_ID = "a1b2c3d4-5678-9012-abcd-ef1234567890"
SESSION_PATH = "/api/v1/settings/publish/social/login-sessions/"
SESSION_UPSTREAM = "/login-sessions/" + SESSION_ID
SESSION_ROW = {"id": SESSION_ID, "state": "pending", "platform": "douyin",
               "account_name": "模拟登录", "expires_at": None}


def session_cases(sidecar, ports):
    mode(sidecar, 200, SESSION_ROW)
    for form in (SESSION_ID, SESSION_ID.upper(), SESSION_ID.replace("-", ""),
                 "%7B" + SESSION_ID + "%7D", "urn:uuid:" + SESSION_ID):
        before = len(calls(sidecar))
        exact(ports, SESSION_PATH + form, json_response(200, SESSION_ROW), AUTH)
        assert calls(sidecar)[before:] == [(SESSION_UPSTREAM, TOKEN)] * 2
    # Query is not extracted, forwarded, or allowed to override the fixed path.
    before = len(calls(sidecar))
    exact(ports, SESSION_PATH + SESSION_ID + "?platform=evil&path=/accounts",
          json_response(200, SESSION_ROW), AUTH)
    assert calls(sidecar)[before:] == [(SESSION_UPSTREAM, TOKEN)] * 2
    before = len(calls(sidecar))
    for form in ("bad", "1234", SESSION_ID[:-1], "g" + SESSION_ID[1:], "douyin"):
        rust, c = compare(ports, SESSION_PATH + form, AUTH)
        assert rust == c and rust.status == 400, (form, rust, c)
        exact(ports, SESSION_PATH + form, json_response(401, {"detail": "not authorized"}), {})
    exact(ports, SESSION_PATH + SESSION_ID, json_response(401, {"detail": "not authorized"}), {})
    assert len(calls(sidecar)) == before
    # Router/percent decoding may differ; neither runtime may send a malformed
    # UUID/path to the sidecar. These are rejection-only, not exact wire claims.
    for form in (SESSION_ID + "%2Fother", "%2F%2Fexample.test", "bad%00suffix",
                 SESSION_ID + "%00suffix",
                 SESSION_ID + "%3Fpath=accounts", SESSION_ID + "%23fragment"):
        for index, port in enumerate(ports):
            try:
                response = request(port, SESSION_PATH + form, AUTH)
            except RemoteDisconnected:
                # libwebsockets can reject encoded NUL before dispatch.
                assert index == 1 and form in ("bad%00suffix", SESSION_ID + "%00suffix"), (index, form)
            else:
                assert response.status in (400, 404), (form, response)
    assert len(calls(sidecar)) == before
    for code, payload, expected in (
            (200, {"id": SESSION_ID, "state": "success"}, json_response(200, {"id": SESSION_ID, "state": "success"})),
            (404, {"detail": "session not found"}, json_response(404, {"detail": "resource not found: session not found"})),
            (409, {"detail": "session expired"}, json_response(409, {"detail": "conflict: session expired"})),
            (403, {}, json_response(401, {"detail": "not authorized"})),
            (502, {}, json_response(502, {"detail": "upstream temporarily unavailable"}))):
        before = len(calls(sidecar))
        mode(sidecar, code, payload)
        exact(ports, SESSION_PATH + SESSION_ID, expected, AUTH)
        assert calls(sidecar)[before:] == [(SESSION_UPSTREAM, TOKEN)] * 2
    print("PASS GET login-session canonical UUID/path, query isolation, errors/auth and exact Rust/C results", flush=True)


def cancel_request(port, path, auth=AUTH, body=None, method="DELETE"):
    headers = dict(auth)
    if body is not None:
        headers["Content-Type"] = "application/json"
    try:
        response = urlopen(Request(f"http://127.0.0.1:{port}" + path, method=method,
                                   headers=headers, data=body), timeout=10)
    except HTTPError as error:
        response = error
    with response:
        media_type = response.headers.get("Content-Type")
        raw = response.read()
        return Response(response.status, media_type, json.loads(raw) if media_type == "application/json" else raw, ())


def cancel_cases(sidecar, ports):
    expected_row = {"id": SESSION_ID, "state": "canceled"}
    exact_wire = ("DELETE", SESSION_UPSTREAM, TOKEN, b"")
    mode(sidecar, 200, expected_row)
    for form, body in ((SESSION_ID, None), (SESSION_ID.upper(), None),
                       (SESSION_ID.replace("-", ""), None), ("%7B" + SESSION_ID + "%7D", None),
                       ("urn:uuid:" + SESSION_ID, None),
                       (SESSION_ID + "?path=/accounts&platform=evil", b"not-json")):
        before = len(calls(sidecar))
        pair = [cancel_request(port, SESSION_PATH + form, body=body) for port in ports]
        assert pair == [json_response(200, expected_row)] * 2, (form, pair)
        assert sidecar.wire_requests[before:] == [exact_wire] * 2
    before = len(calls(sidecar))
    for form in ("bad", SESSION_ID[:-1], "douyin"):
        pair = [cancel_request(port, SESSION_PATH + form) for port in ports]
        assert pair[0] == pair[1] and pair[0].status == 400, (form, pair)
        assert [cancel_request(port, SESSION_PATH + form, auth={}) for port in ports] == [
            json_response(401, {"detail": "not authorized"})] * 2
    assert [cancel_request(port, SESSION_PATH + SESSION_ID, auth={}) for port in ports] == [
        json_response(401, {"detail": "not authorized"})] * 2
    for form in (SESSION_ID + "%00suffix", SESSION_ID + "%2Fother",
                 SESSION_ID + "%3Fpath=accounts", SESSION_ID + "%23fragment"):
        for index, port in enumerate(ports):
            try:
                response = cancel_request(port, SESSION_PATH + form)
            except RemoteDisconnected:
                assert index == 1 and form == SESSION_ID + "%00suffix"
            else:
                assert response.status in (400, 404), (form, response)
    assert len(calls(sidecar)) == before
    for code, payload, expected in (
            (404, {"detail": "session not found"}, json_response(404, {"detail": "resource not found: session not found"})),
            (409, {"detail": "session expired"}, json_response(409, {"detail": "conflict: session expired"})),
            (422, {"detail": "invalid"}, json_response(400, {"detail": "invalid input: invalid"})),
            (403, {}, json_response(401, {"detail": "not authorized"})),
            (302, {"detail": "redirect"}, json_response(502, {"detail": "upstream temporarily unavailable"})),
            (502, {}, json_response(502, {"detail": "upstream temporarily unavailable"}))):
        before = len(calls(sidecar))
        mode(sidecar, code, payload)
        pair = [cancel_request(port, SESSION_PATH + SESSION_ID) for port in ports]
        assert pair == [expected] * 2, (code, pair)
        assert sidecar.wire_requests[before:] == [exact_wire] * 2, "unexpected redirect/retry or body"
    print("PASS DELETE login-session exact cancel method/path/no body, UUID/auth/errors, malformed path rejected, no retry/redirect", flush=True)


def health_cases(sidecar,ports):
    before=len(calls(sidecar))
    exact(ports,HEALTH,json_response(401,{"detail":"not authorized"}),{})
    exact(ports,HEALTH,json_response(401,{"detail":"not authorized"}),{"x-videoroll-v2-internal-token":"wrong"})
    assert len(calls(sidecar))==before
    expected_wire=("GET","/health",TOKEN,b"")
    health={"status":"ok","driver":"sau"}
    mode(sidecar,200,health)
    for suffix in ("","?platform=wrong&path=/accounts"):
        before=len(calls(sidecar))
        exact(ports,HEALTH+suffix,json_response(200,health),AUTH)
        assert sidecar.wire_requests[before:]==[expected_wire]*2
    unavailable=json_response(502,{"detail":"upstream temporarily unavailable"})
    for code,value,expected in (
        (400,{"detail":"invalid"},json_response(400,{"detail":"invalid input: invalid"})),
        (403,{},json_response(401,{"detail":"not authorized"})),
        (404,{"detail":"missing"},json_response(404,{"detail":"resource not found: missing"})),
        (409,{"detail":"busy"},json_response(409,{"detail":"conflict: busy"})),
        (302,{"detail":"redirect"},unavailable),
        (503,{"detail":"offline"},unavailable),
    ):
        before=len(calls(sidecar));mode(sidecar,code,value)
        exact(ports,HEALTH,expected,AUTH)
        assert sidecar.wire_requests[before:]==[expected_wire]*2
    for payload in (b"{bad",b" "*(256*1024+1)):
        before=len(calls(sidecar));mode(sidecar,200,payload,raw=True)
        exact(ports,HEALTH,unavailable,AUTH)
        assert sidecar.wire_requests[before:]==[expected_wire]*2
    # Orchestrator readiness is not a sidecar probe and stays independently
    # available when the synthetic SAU health is unavailable.
    before=len(calls(sidecar))
    for port in ports:assert request(port,"/health").status==200
    assert len(calls(sidecar))==before
    print("PASS Rust-native SAU health extension auth, fixed GET/HMAC, query bounds and errors versus own readiness",flush=True)


def main():
    sidecar = Sidecar()
    thread = threading.Thread(target=sidecar.serve_forever, daemon=True)
    thread.start()
    old = f.env_for
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-sau-read-contract-") as directory:
            root = Path(directory)
            origin = f"http://127.0.0.1:{sidecar.server_port}"
            f.env_for = env_with(old, origin, work=root/"empty-workdir")
            instances = []
            try:
                for binary in (f.RUST, f.C):
                    instances.append(f.start(binary, root, db))
                ports = [i[2] for i in instances]
                state_sql = """SELECT jsonb_build_object(
                    'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
                    'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),
                    'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s),
                    'publish_jobs',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p)
                )::text"""
                before_state = f.sql(state_sql)
                mode(sidecar, 200, ROWS)
                check(sidecar, ports, "", json_response(200, ROWS), "/accounts")
                for platform in ("douyin", "xiaohongshu", "kuaishou"):
                    check(sidecar, ports, "?platform=" + platform, json_response(200, ROWS),
                          "/accounts?platform=" + platform)
                check(sidecar, ports, "?platf%6Frm=douyin", json_response(200, ROWS),
                      "/accounts?platform=douyin")
                check(sidecar, ports, "?platform_extra=douyin", json_response(200, ROWS), "/accounts")
                bad = json_response(400, {"detail": "invalid input: unsupported SAU platform"})
                for query in ("?platform", "?platform=", "?platform=bilibili",
                              "?platform=%2Faccounts", "?platform=Douyin"):
                    check(sidecar, ports, query, bad)
                duplicate = Response(400, "text/plain; charset=utf-8",
                    b"Failed to deserialize query string: duplicate field `platform`", ())
                check(sidecar, ports, "?platform=douyin&platform=douyin", duplicate)
                check(sidecar, ports, "", json_response(401, {"detail": "not authorized"}), headers={})
                check(sidecar, ports, "?platform=invalid",
                      json_response(401, {"detail": "not authorized"}), headers={})

                for upstream, expected, detail in (
                        (400, 400, "invalid input: fixture error"),
                        (422, 400, "invalid input: fixture error"),
                        (401, 401, "not authorized"), (403, 401, "not authorized"),
                        (404, 404, "resource not found: fixture error"),
                        (409, 409, "conflict: fixture error"),
                        (429, 502, "upstream temporarily unavailable"),
                        (503, 502, "upstream temporarily unavailable")):
                    mode(sidecar, upstream, {"detail": "fixture error"})
                    check(sidecar, ports, "", json_response(expected, {"detail": detail}), "/accounts")
                mode(sidecar, 404, {"detail": 7})
                check(sidecar, ports, "", json_response(404, {"detail": "resource not found: SAU rejected the request"}), "/accounts")
                mode(sidecar, 409, {"detail": "😀" * 300})
                check(sidecar, ports, "", json_response(409, {"detail": "conflict: " + "😀" * 256}), "/accounts")
                mode(sidecar, 400, b'{"detail":"first","detail":"last"}', raw=True)
                check(sidecar, ports, "", json_response(400, {"detail": "invalid input: last"}), "/accounts")
                mode(sidecar, 200, b'"' + b"x" * 262142 + b'"', raw=True)
                check(sidecar, ports, "", json_response(200, "x" * 262142), "/accounts")
                unavailable = json_response(502, {"detail": "upstream temporarily unavailable"})
                for status, raw in ((200, b"bad-json"), (204, b""), (200, b'"' + b"x" * 262144 + b'"'),
                                    (302, b'{"detail":"do not follow"}')):
                    mode(sidecar, status, raw, raw=True)
                    check(sidecar, ports, "", unavailable, "/accounts")

                health_cases(sidecar, ports)
                session_cases(sidecar, ports)
                cancel_cases(sidecar, ports)
                mode(sidecar, 200, ROWS, delay=3.0)
                c_port = ports[1]
                before = len(calls(sidecar))
                with ThreadPoolExecutor(max_workers=3) as pool:
                    slow = [pool.submit(get, c_port), pool.submit(get, c_port, SESSION_PATH + SESSION_ID)]
                    wait_calls(sidecar, before + 2)
                    start = time.monotonic()
                    assert get(c_port, "/health", auth={}, timeout=1)[0] == 200
                    assert time.monotonic() - start < .5 and all(not x.done() for x in slow)
                    # Workdir GET has an independent worker quota.
                    assert get(c_port, "/api/v1/maintenance/workdir")[0] == 200
                    assert get(c_port) == get(c_port, SESSION_PATH + SESSION_ID) == (503, {"detail": "social account service busy"})
                    assert cancel_request(c_port, SESSION_PATH + SESSION_ID) == json_response(503, {"detail": "social account service busy"})
                    assert get(c_port,HEALTH)==(503,{"detail":"social account service busy"})
                    assert all(x.result(timeout=8) == (200, ROWS) for x in slow)
                    before = len(calls(sidecar))
                    in_flight = pool.submit(retry_busy, c_port)
                    abandoned_socket = abandoned(c_port, HEALTH)
                    try:
                        wait_calls(sidecar, before + 2)
                    finally:
                        abandoned_socket.close()
                    replacement = pool.submit(retry_busy, c_port)
                    wait_calls(sidecar, before + 3, timeout=2.5)
                    assert not in_flight.done(), "disconnect did not recycle worker quota"
                    assert replacement.result(timeout=8) == (200, ROWS)
                    assert in_flight.result(timeout=8) == (200, ROWS)
                assert f.sql(state_sql) == before_state, "SAU proxy mutated orchestration DB state"
                print("PASS local SAU transport, HMAC, bounds, exact responses, concurrent health, independent workdir quota and disconnect cancellation", flush=True)
                mode(sidecar, 200, ROWS, delay=10.0)
                before = len(calls(sidecar))
                abandoned_socket = abandoned(c_port, SESSION_PATH + SESSION_ID, "DELETE")
                try:
                    wait_calls(sidecar, before + 1)
                    assert sidecar.wire_requests[before:] == [("DELETE", SESSION_UPSTREAM, TOKEN, b"")]
                    process = instances[1][0]
                    process.terminate()
                    assert process.wait(timeout=5) == 0
                finally:
                    abandoned_socket.close()
                print("PASS in-flight synthetic session DELETE canceled and drained on server shutdown", flush=True)
            finally:
                for instance in reversed(instances):
                    f.stop(instance)

            # Config tests always use a local/invalid origin. Rejection must
            # occur before any HMAC is sent; do not probe external addresses.
            mode(sidecar, 200, ROWS)
            for candidate, secret, expected in (
                    (None, SECRET, json_response(502, {"detail": "upstream temporarily unavailable"})),
                    (origin, "too-short", json_response(502, {"detail": "upstream temporarily unavailable"})),
                    (origin, None, json_response(502, {"detail": "upstream temporarily unavailable"})),
                    ("not-a-url", SECRET, json_response(400, {"detail": "invalid input: invalid SAU sidecar endpoint"})),
                    *[(item, SECRET, json_response(400, {"detail": "invalid input: SAU sidecar must be an HTTPS origin or a local HTTP origin"}))
                      for item in (origin + "/base", origin + "?", origin + "#",
                                   origin.replace("127.0.0.1", "127.0.0.2"),
                                   origin.replace("127.0.0.1", "user:password@127.0.0.1"),
                                   origin.replace("127.0.0.1", "[::1]"),
                                   origin.replace("http:", "ftp:"))]):
                f.env_for = env_with(old, candidate, secret)
                pair = []
                try:
                    for binary in (f.RUST, f.C):
                        pair.append(f.start(binary, root, db))
                    check(sidecar, [x[2] for x in pair], "", expected)
                    before = len(calls(sidecar))
                    assert [cancel_request(x[2], SESSION_PATH + SESSION_ID) for x in pair] == [expected] * 2
                    exact([x[2] for x in pair],HEALTH,expected,AUTH)
                    assert len(calls(sidecar)) == before
                finally:
                    for instance in reversed(pair):
                        f.stop(instance)
            print("PASS absent/short secret and invalid/non-root/untrusted origin parity with zero sidecar calls", flush=True)
    finally:
        f.env_for = old
        sidecar.shutdown()
        sidecar.server_close()
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
