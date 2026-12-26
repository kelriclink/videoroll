"""Run with VR_WITH_SAU_CHECK_PROXY=ON, disposable PG and a loopback mock."""
from contextlib import ExitStack
from pathlib import Path
import subprocess
import tempfile
import threading
from unittest.mock import patch

import social_accounts_differential as s

f = s.f


class CheckHandler(s.Handler):
    do_POST = s.Handler.respond


def run(mock, ports):
    account = s.SESSION_ID
    wire = ("POST", "/accounts/" + account + "/check", s.TOKEN, b"")
    row = {"account_id": account, "status": "pending"}

    def post(port, value, headers=s.AUTH):
        path = s.PATH + "/" + value + "/check?ignored=yes"
        return s.cancel_request(port, path, auth=headers, method="POST")

    for value in (account, account.upper(), account.replace("-", "")):
        s.mode(mock, 200, row)
        before = len(s.calls(mock))
        assert [post(p, value) for p in ports] == [s.json_response(200, row)] * 2
        assert mock.wire_requests[before:] == [wire] * 2
    before = len(s.calls(mock))
    invalid = [post(p, "bad") for p in ports]
    assert invalid[0] == invalid[1] and invalid[0].status == 400, invalid
    assert [post(p, account, {}) for p in ports] == [s.json_response(401, {"detail": "not authorized"})] * 2
    assert len(s.calls(mock)) == before
    for status, prefix in [(404, "resource not found: "), (409, "conflict: ")]:
        s.mode(mock, status, {"detail": "fixture"})
        before = len(s.calls(mock))
        pair = [post(p, account) for p in ports]
        assert pair == [s.json_response(status, {"detail": prefix + "fixture"})] * 2, pair
        assert mock.wire_requests[before:] == [wire] * 2
    print("PASS 7 Rust/C account check pairs, exact responses and upstream calls")


def main():
    with ExitStack() as stack:
        mock = stack.enter_context(s.Sidecar())
        mock.RequestHandlerClass = CheckHandler
        threading.Thread(target=mock.serve_forever, daemon=True).start()
        stack.callback(mock.shutdown)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = f.initialize()
        origin = f"http://127.0.0.1:{mock.server_port}"
        stack.enter_context(patch.object(f, "env_for", s.env_with(f.env_for, origin, work=root/"work")))
        ports = []
        for binary in (f.RUST, f.C):
            instance = f.start(binary, root, db)
            stack.callback(f.stop, instance)
            ports.append(instance[2])
        run(mock, ports)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
