"""Native SAU cancellation through both HTTP servers, private PG, no browser."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch
from uuid import uuid4

import sau_native_read_differential as http
import sau_login_cancel_differential as cases
from bilibili_p2_admission_differential import init

f = http.f


def cancel(base, session, auth=http.AUTH):
    return http.call(base, "/login-sessions/" + session, "DELETE", auth)


def exercise(rust, c, disabled):
    for status in ("pending", "processing", "completed", "failed"):
        pair = []
        for base in (rust, c):
            sid = cases.seed(status, result={"state": "starting"})
            before = cases.state(sid)
            reply = cancel(base, sid)
            assert reply.status == 200 and reply.body["id"] == sid, reply
            after = cases.state(sid)
            cases.assert_transition(before, after, reply.body, status)
            assert http.call(base, "/login-sessions/" + sid, "GET", http.AUTH) == reply
            if status != "processing":
                assert cancel(base, sid) == reply and cases.state(sid) == after
            pair.append(cases.normalize(reply.body, after, sid, status))
            f.sql(f"DELETE FROM operation_inbox WHERE id='{sid}'")
        assert pair[0] == pair[1], status
        print("PASS", status, flush=True)

    missing = str(uuid4())
    foreign = cases.seed("pending", "rust-sau-check")
    original = cases.state(foreign)
    for sid, code in [(foreign, 404), (missing, 404), ("bad", 400)]:
        left, right = (cancel(base, sid) for base in (rust, c))
        assert left == right and left.status == code, (left, right)
    assert cases.state(foreign) == original

    sid = cases.seed("pending")
    before = cases.state(sid)
    assert cancel(disabled, sid).status == 501
    for auth, code in [({}, 401), ({"x-videoroll-internal-token": "bad"}, 403)]:
        assert all(cancel(base, sid, auth).status == code for base in (rust, c))
    assert cases.state(sid) == before
    with ThreadPoolExecutor(max_workers=2) as pool:
        replies = list(pool.map(lambda _: cancel(c, sid), range(2)))
    assert replies[0] == replies[1] and replies[0].status == 200, replies
    after = cases.state(sid)
    cases.assert_transition(before, after, replies[0].body, "pending")
    assert cancel(rust, sid) == replies[0] and cases.state(sid) == after
    print("PASS wrong engine, missing, malformed, disabled, auth, concurrent replay")


def main():
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        db = init(root)

        def launch(binary):
            item = http.launch(binary, root, db)
            stack.callback(http.stop, item)
            return item[2]

        rust = launch(http.RUST)
        disabled = launch(f.C)
        old = http.env
        with patch.object(http, "env", lambda *args: dict(old(*args), VIDEOROLL_C_SAU_LOGIN_CANCEL="true")):
            c = launch(f.C)
        exercise(rust, c, disabled)


if __name__ == "__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
