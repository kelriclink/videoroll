#!/usr/bin/env python3
"""Future standalone private socketpair fixture; no listener, DNS or PG.
No Rust process launched: expected refusal details are literal source from
egress_gateway_v1.rs fetch_http, fetch, request_headers, target and endpoint.
Existing extracted Rust policy differential remains the independent oracle.
The C 501 is a hold, not a Rust result. Never send a live network request.
"""
import hashlib
import hmac
import json
import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

SECRET = "disposable-egress-private-h1-secret"
TOKEN = b"v1." + hmac.new(SECRET.encode(), b"videoroll-internal-service:v1",
                          hashlib.sha256).hexdigest().encode()
AUTH = b"X-Videoroll-Internal-Token: " + TOKEN + b"\r\n"

def frame(body=b"", auth=AUTH, target=b"/fetch", method=b"POST",
          framing=None):
    if framing is None:
        framing = b"Content-Length: " + str(len(body)).encode() + b"\r\n"
    return method + b" " + target + b" HTTP/1.1\r\nHost: fixture.invalid\r\n" + auth + framing + b"\r\n" + body

def pair(binary, raw, *, eof=True, wait=3):
    left, right = socket.socketpair()
    process = None
    pidfd = None
    try:
        fd = right.fileno()
        command = [str(binary), str(fd)]
        process = subprocess.Popen(command, pass_fds=(fd,), stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                   env={"INTERNAL_API_SECRET": SECRET}, start_new_session=True)
        pidfd = os.pidfd_open(process.pid)
        right.close()
        # Child must be the exact reviewed executable, not a wrapper or a
        # recycled PID. The child has no subprocess or network authority.
        limit = time.monotonic() + 1
        while time.monotonic() < limit:
            if process.poll() is not None:
                raise AssertionError("unexpected early exit")
            proc = Path("/proc") / str(process.pid)
            if (proc / "exe").resolve() == binary:
                args = (proc / "cmdline").read_bytes().split(b"\0")
                assert args == [os.fsencode(x) for x in command] + [b""]
                assert os.getpgid(process.pid) == process.pid == os.getsid(process.pid)
                break
            time.sleep(.005)
        else:
            raise AssertionError("exact fixture child not observed")
        left.settimeout(wait)
        left.sendall(raw)
        if eof:
            left.shutdown(socket.SHUT_WR)
        data = b""
        while True:
            chunk = left.recv(1024)
            if not chunk:
                break
            data += chunk
            assert len(data) <= 1024
        assert process.wait(timeout=2) == 0
        head, body = data.split(b"\r\n\r\n", 1)
        lines = head.split(b"\r\n")
        status = int(lines[0].split(b" ")[1])
        assert b"Content-Length: " + str(len(body)).encode() in lines
        assert b"Connection: close" in lines
        if body:
            assert b"Content-Type: application/json" in lines
        return status, json.loads(body) if body else None
    finally:
        left.close()
        right.close()
        if process is not None and process.poll() is None:
            assert pidfd is not None, "uncertain private fixture child ownership"
            signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            process.wait(timeout=2)
        if pidfd is not None:
            os.close(pidfd)

def expect(binary, raw, code, detail=None, **kw):
    actual = pair(binary, raw, **kw)
    assert actual == (code, {"detail": detail} if detail else None), actual

def main():
    assert len(sys.argv) == 3, "usage: fixture exact-binary exact-sha256"
    binary = Path(sys.argv[1]).resolve(strict=True)
    assert hashlib.sha256(binary.read_bytes()).hexdigest() == sys.argv[2]
    invalid, forbidden = "invalid egress request JSON", "egress DNS resolution returned a non-global address"
    too_large = "egress request body is too large"
    for auth, code, detail in (
        (b"", 401, "internal service credentials required"),
        (b"X-Videoroll-Internal-Token: wrong\r\n", 403, "invalid internal service credentials"),
        (AUTH + AUTH, 403, "invalid internal service credentials")):
        # No body sent, no EOF: auth must return before attempting body read.
        expect(binary, frame(auth=auth, framing=b"Content-Length: 999999\r\n"),
               code, detail, eof=False)
    for target in (b"/%66etch", b"/fetch/", b"/fetch%3Fx=1", b"/api/v1/fetch"):
        expect(binary, frame(target=target), 404)
    expect(binary, frame(method=b"GET"), 405)
    expect(binary, frame(b"{", target=b"/fetch?literal=1"), 422, invalid)
    expect(binary, frame(b'{"url":""}'), 422, "invalid egress request URL length")
    expect(binary, frame(b'{"url":"https://synthetic.invalid/","redirects":6}'), 422,
           "egress request limits are invalid")
    expect(binary, frame(b'{"url":"https://synthetic.invalid/","headers":{"x":"a\\r\\nb"}}'), 403,
           "egress request contains an invalid header")
    for url in ("http://127.0.0.1/", "http://10.0.0.2/", "http://169.254.169.254/",
                "http://[::1]/", "http://[fc00::1]/"):
        expect(binary, frame(json.dumps({"url": url}).encode()), 403, forbidden)
    expect(binary, frame(b'{"url":"file:///no-read"}'), 403, "egress URL scheme must be HTTP or HTTPS")
    expect(binary, frame(b'{"url":"https://synthetic.invalid/"}'), 501,
           "C egress fetch is not migrated yet")
    expect(binary, frame(framing=b"Content-Length: 32769\r\n"), 413, too_large, eof=False)
    expect(binary, frame(b"{", framing=b"Content-Length: 2\r\n"), 413, too_large)
    expect(binary, frame(framing=b"Content-Length: 1\r\n"), 408,
           "egress request body deadline exceeded", eof=False, wait=13)
    for framing in (b"Content-Length: 0\r\nContent-Length: 0\r\n",
                    b"Content-Length: 0\r\nTransfer-Encoding: chunked\r\n",
                    b"Expect: 100-continue\r\nContent-Length: 0\r\n"):
        expect(binary, frame(framing=framing), 400, "unsupported egress request framing")
    print("private one-shot egress refusal and hold frames passed (not transport parity)")
if __name__ == "__main__":
    main()
